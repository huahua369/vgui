// The same windowless O3 Vulkan acceptance suite exercises both SDL3 renderers.
#include <glm/glm.hpp>
#include "ovg.h"
#include "ovg_colr.h"
#include "ovg_colr_sdl3.h"
#include "ovg_atlas_writes.h"
#include "ovg_fonts.h"
#include "ovg_text_gradient.h"
#ifdef TEST_VGUI_SDL3
#include <vgui/vgui.h>
#include <vgui/backend/vgui_renderer_sdl3.h>
#else
#include "ovg_renderer_sdl3.h"
#endif
#include "gpu_test_util.h"
#include "vulkan_test_device.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

void ovg_image_update(rvg_t*, vg_image_t*, vg_image_desc_t*);
#ifndef TEST_VGUI_SDL3
SDL_GPUCommandBuffer* ovg_get_command_buffer(ovg_ctx_t*);
#endif

namespace {

constexpr auto format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
constexpr uint32_t solid = 0xff2fad13; // Legacy body color, not a gradient color.
constexpr std::array<ovg_text_gradient_stop, 2> black_white{{{0,0xff000000}, {1,0xffffffff}}};
constexpr ovg_text_gradient horizontal{{0,0},{1,0},black_white};
constexpr char o1_file[] = OVG_TEXT_GRADIENT_FONT_DIR "/ovg-color-glyph-fixture/OvgColorGlyphFixture.ttf";
constexpr char o2_file[] = OVG_COLR_FIXTURE_DIR "/OvgColrFixture.ttf";
constexpr char cjk_file[] = OVG_TEXT_GRADIENT_FONT_DIR "/DesignerSansSC.ttf";
constexpr char v0[] = "\xf0\x9f\x98\x83", v1[] = "\xf0\x9f\x98\x80", o2_v1[] = "\xf0\x9f\x98\x84";
constexpr char cjk[] = "\xe4\xb8\xad";
#ifdef TEST_VGUI_SDL3
constexpr const char* backend = "VGUI";
using device_t = vgpu_device_t;
using renderer_t = vgpu_ctx_t;
constexpr auto destroy_fbo = vgpu_destroy_fbo;
constexpr auto color_texture = vgpu_fbo_color_texture;
constexpr auto render_gradient = vgpu_text_gradient_render_sdl3;
constexpr auto render_colr = vgpu_colr_render_sdl3;
#else
constexpr const char* backend = "OVG";
using device_t = ovg_device_t;
using renderer_t = ovg_ctx_t;
constexpr auto destroy_fbo = free_vgfbo_sdl3;
constexpr auto color_texture = ovg_fbo_color_texture;
constexpr auto render_gradient = ovg_text_gradient_render_sdl3;
constexpr auto render_colr = ovg_colr_render_sdl3;
#endif

int failures = 0;

bool check(bool ok, const char* label, const char* detail)
{
    if (!ok) {
        ++failures;
        std::fprintf(stderr,"FAIL %s / %s: %s\n",backend,label,detail);
    }
    return ok;
}

struct frame {
    int width = 0, height = 0;
    std::vector<uint32_t> pixels;
    uint32_t at(int x, int y) const { return pixels[static_cast<size_t>(y) * width + x]; }
};

int channel(uint32_t p, int shift) { return int((p >> shift) & 255); }

bool pixel(const frame& f, const char* label, int x, int y, uint32_t expected, int tol = 0)
{
    if (!check(x >= 0 && y >= 0 && x < f.width && y < f.height && !f.pixels.empty(), label,"readback sample in bounds"))
        return false;
    const auto actual = f.at(x,y);
    for (int i = 0; i != 32; i += 8) {
        if (std::abs(channel(actual,i) - channel(expected,i)) <= tol) continue;
        ++failures;
        std::fprintf(stderr,"FAIL %s / %s: (%d,%d) ABGR=%08x expected=%08x tolerance=%d\n",
            backend,label,x,y,actual,expected,tol);
        return false;
    }
    return true;
}

struct fixture {
    std::unique_ptr<font_cache_cx, decltype(&free_font_cache)> cache{new_font_cache(),free_font_cache};
    std::vector<unsigned char> bytes;
    font_familys_t* family = nullptr;
    int expected_faces;

    explicit fixture(const char* path = o1_file, const char* fallback = nullptr) : expected_faces(fallback ? 2 : 1) {
        if (!cache || !load(path,"GradientPrimary",bytes)) return;
        std::vector<unsigned char> fallback_bytes;
        if (fallback && !load(fallback,"GradientFallback",fallback_bytes)) return;
        family = new_font_family(cache.get(),fallback ? "GradientPrimary,GradientFallback" : "GradientPrimary",nullptr);
    }
    ~fixture() { if (family) delete_font_family(family); }
    bool valid() const { return family && family->count == expected_faces; }

private:
    bool load(const char* path, const char* name, std::vector<unsigned char>& data) {
        std::ifstream file(path,std::ios::binary | std::ios::ate);
        const std::streamoff n = file.tellg();
        if (n <= 0 || n > (std::numeric_limits<long>::max)()) return false;
        data.resize(static_cast<size_t>(n));
        return file.seekg(0).read(reinterpret_cast<char*>(data.data()),n) &&
            load_font_from_memory(cache.get(),data.data(),static_cast<long>(n),name);
    }
};

struct scene {
    ovg_ctx_cb* cb;
    rvg_t* vg;

    void rect(float x, float y, float w, float h, uint32_t color) {
        cb->new_path(vg);
        cb->set_source_color(vg,color);
        cb->rectangle(vg,x,y,w,h);
        cb->fill(vg);
    }
    void draw_text(text_st_t t, text_style_t style, text_box_rt box,
        const ovg_text_gradient* brush = nullptr, const ovg_text_gradient_test_options* options = nullptr) {
        if (brush || options) ovg_add_text_gradient(vg,&t,&style,&box,brush,options);
        else cb->add_text(vg,&t,&style,&box);
    }
    void text(const fixture& font, const char* utf8, int size, float x, float y, uint32_t color = solid,
        const ovg_text_gradient* brush = nullptr, const ovg_text_gradient_test_options* options = nullptr) {
        text_st_t t{};
        t.text = utf8;
        t.text_len = -1;
        t.pos = {x,y};
        text_style_t style{};
        style.family = font.family;
        style.fontsize = static_cast<float>(size);
        style.color = color;
        text_box_rt box{};
        box.baseline = size;
        draw_text(t,style,box,brush,options);
    }
    void clip(int x, int y, int w, int h) {
        glm::ivec4 r(x,y,w,h);
        cb->set_clip_rect(vg,&r);
    }
    void unclip() {
        clip(0,0,-1,-1);
        cb->reset_clip(vg,1);
    }
    void matrix(const glm::mat3x2& m) { cb->set_matrix(vg,&m); }
    void opacity(float a) { cb->set_opacity(vg,a); }
};

enum class target_kind { unorm, srgb, msaa4 };

// Shared contract for ovg_text_gradient_gpu_state.h: use probe::render (callback
// receives scene&), fixture, frame, check/pixel/rgba, and scene::draw_text for
// bespoke styles or scene::text for the fixed O1 A. Every render verifies a
// different frame marker and physical-pixel readback before returning true.
struct probe {
    SDL_GPUDevice* gpu = nullptr;
    device_t* device = nullptr;
    renderer_t* renderer = nullptr;
    vg_fbo_t fbo{};
    ovg_ctx_cb* cb = new_ctx_cb();
    rvg_t* canvas = cb ? cb->new_rvg(cb->ac) : nullptr;
    unsigned sequence = 0;
    target_kind kind = target_kind::unorm;
#ifndef TEST_VGUI_SDL3
    SDL_GPUTextureFormat depth = SDL_GPU_TEXTUREFORMAT_INVALID;
#endif

    bool open() {
        if (!check(canvas && SDL_Init(SDL_INIT_VIDEO),"initialization",SDL_GetError())) return false;
        gpu = create_offscreen_vulkan_device(false);
        if (!check(gpu && std::string(SDL_GetGPUDeviceDriver(gpu)) == "vulkan","Vulkan device",SDL_GetError()))
            return false;
#ifdef TEST_VGUI_SDL3
        device = vgpu_create_device(gpu);
#else
        constexpr auto usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        constexpr auto type = SDL_GPU_TEXTURETYPE_2D;
        depth = SDL_GPUTextureSupportsFormat(gpu,SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT,type,usage)
            ? SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT : SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
        if (!check(SDL_GPUTextureSupportsFormat(gpu,depth,type,usage),"stencil device",SDL_GetError())) return false;
        device = new_sdl3gpu_device(gpu);
#endif
        return check(device && resize(640,420),"renderer creation",SDL_GetError());
    }
    void release_target() {
        if (fbo.ctx) destroy_fbo(&fbo);
        fbo = {};
        if (!renderer) return;
#ifdef TEST_VGUI_SDL3
        vgpu_destroy_context(renderer);
#else
        free_ovgctx_sdl3(renderer);
#endif
        renderer = nullptr;
    }
    ~probe() {
        if (gpu) SDL_WaitForGPUIdle(gpu);
        release_target();
#ifdef TEST_VGUI_SDL3
        if (device) vgpu_destroy_device(device);
#else
        if (device) free_sdl3gpu_device(device);
#endif
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
        if (canvas) cb->destroy_rvg(canvas);
        if (cb) free_ctx_cb(cb);
    }
    bool resize(int w, int h, target_kind target = target_kind::unorm) {
        if (target == kind && color_texture(&fbo) && fbo.width == static_cast<unsigned>(w) &&
            fbo.height == static_cast<unsigned>(h)) return true;
        if (!SDL_WaitForGPUIdle(gpu)) return false;
        const auto color = target == target_kind::srgb ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB : format;
        const auto samples = target == target_kind::msaa4 ? SDL_GPU_SAMPLECOUNT_4 : SDL_GPU_SAMPLECOUNT_1;
        if (renderer && target != kind) release_target();
        if (!renderer) {
#ifdef TEST_VGUI_SDL3
            renderer = vgpu_create_context(device,color,SDL_GPU_TEXTUREFORMAT_INVALID,samples);
#else
            renderer = new_ovgctx_sdl3(device,color,depth,samples);
#endif
        }
        if (!renderer) return false;
        kind = target;
        if (fbo.ctx) destroy_fbo(&fbo);
#ifdef TEST_VGUI_SDL3
        fbo = vgpu_create_fbo(renderer,w,h);
        fbo.clear = true;
#else
        fbo = new_vgfbo_sdl3(renderer,w,h);
#endif
        if (!color_texture(&fbo) || fbo.window || fbo.swapchain) return false;
#ifdef TEST_VGUI_SDL3
        return vgpu_fbo_color_format(&fbo) == color && fbo.samples == samples &&
            bool(fbo.color_msaa_tex) == (samples != SDL_GPU_SAMPLECOUNT_1);
#else
        return fbo.depthStencilTex && bool(fbo.colorTexMS) == (samples != SDL_GPU_SAMPLECOUNT_1);
#endif
    }
    bool read(frame& out, int w, int h) {
        SDL_GPUTransferBufferCreateInfo info{};
        info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        info.size = static_cast<Uint32>(w*h*4);
        auto release = [this](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(gpu,p); };
        const std::unique_ptr<SDL_GPUTransferBuffer,decltype(release)> transfer(SDL_CreateGPUTransferBuffer(gpu,&info),release);
        if (!transfer) return false;
        auto* cmd = SDL_AcquireGPUCommandBuffer(gpu);
        if (!cmd) return false;
        auto* copy = SDL_BeginGPUCopyPass(cmd);
        if (!copy) { SDL_CancelGPUCommandBuffer(cmd); return false; }
        SDL_GPUTextureRegion src{};
        src.texture = color_texture(&fbo);
        src.w = w;
        src.h = h;
        src.d = 1;
        SDL_GPUTextureTransferInfo dst{};
        dst.transfer_buffer = transfer.get();
        SDL_DownloadFromGPUTexture(copy,&src,&dst);
        SDL_EndGPUCopyPass(copy);
        auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (!fence) return false;
        const bool ok = SDL_WaitForGPUFences(gpu,true,&fence,1);
        SDL_ReleaseGPUFence(gpu,fence);
        if (!ok) return false;
        auto* mapped = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(gpu,transfer.get(),false));
        if (!mapped) return false;
        out.width = w;
        out.height = h;
        out.pixels.resize(static_cast<size_t>(w)*h);
        for (auto& p : out.pixels) { p = rgba(mapped[0],mapped[1],mapped[2],mapped[3]); mapped += 4; }
        SDL_UnmapGPUTransferBuffer(gpu,transfer.get());
        return true;
    }

    bool render(const char* label, frame& out, const std::function<void(scene&)>& draw,
        bool srgb_bytes = true, bool enable_colr = false, int width = 640, int height = 420,
        target_kind target = target_kind::unorm, const ovg_colr_test_options* colr_control = nullptr,
        ovg_text_atlas_draw_counts* masks = nullptr, const ovg_text_atlas_test_options* atlas_options = nullptr) {
        if (!check(resize(width,height,target),label,SDL_GetError())) return false;
        canvas->width = width;
        canvas->height = height;
        // Use only linear endpoints for the marker, so its bytes are invariant
        // in the sRGB attachment. Eight opaque squares encode the frame ID.
        if (!check(sequence < 255, label, "unique frame marker not exhausted")) return false;
        const unsigned id = ++sequence;
        struct request {
            ovg_ctx_cb* cb;
            const std::function<void(scene&)>& draw;
            unsigned id;
        } req{cb,draw,id};
        const auto encode = [](void* user, rvg_t* vg) {
            const auto& r = *static_cast<request*>(user);
            scene s{r.cb,vg};
            s.matrix(glm::mat3x2(1));
            s.opacity(1);
            s.unclip();
            for (int bit = 0; bit < 8; ++bit)
                s.rect(4.f + 4*bit,4,4,4,(r.id & (1u << bit)) ? 0xffffffffu : 0xff000000u);
            r.draw(s);
        };
        if (colr_control) {
            const ovg_colr_sdl3_observer observer{.options = colr_control};
            render_colr(canvas,&fbo,srgb_bytes,encode,&req,&observer);
        } else if (!check(render_gradient(canvas,&fbo,srgb_bytes,encode,&req,enable_colr,masks,atlas_options),label,"frame submitted")) {
            return false;
        }
        if (!check(read(out,width,height),label,"Vulkan download and fence")) return false;
        for (int bit = 0; bit < 8; ++bit)
            if (!pixel(out,label,6 + 4*bit,6,(id & (1u << bit)) ? 0xffffffffu : 0xff000000u)) return false;
        return true;
    }
};

// Primary fixture A: upem 1000, advance 600, and (-Y) design units from baseline.
constexpr glm::vec2 a_ink{500,240}; // In the crossbar, not the counter or open bottom.
constexpr glm::vec2 a_hole{500,430};
constexpr glm::vec2 a_empty{500,65};

glm::vec2 a_point(glm::vec2 origin, int baseline, int size, glm::vec2 point = a_ink)
{
    return origin + glm::vec2(0,baseline) + point * glm::vec2(size/1000.f,-size/1000.f);
}

// Additional pixel acceptance cases are defined below the shared harness.

#include "ovg_text_gradient_gpu_state.h"
} // namespace

namespace {

constexpr glm::mat3x2 identity(1);

struct sample_point {
    glm::ivec2 pixel;
    glm::vec2 logical_center;
};

sample_point locate(const glm::mat3x2& m, glm::vec2 at)
{
    const glm::ivec2 p(glm::floor(m * glm::vec3(at,1)));
    // Predict the gradient at the physical sample center, not at the logical
    // position rounded into that pixel. Invert just the test's known affine.
    const auto q = glm::vec2(p) + glm::vec2(.5f) - m[2];
    const float det = m[0].x*m[1].y - m[0].y*m[1].x;
    return {p, {(q.x*m[1].y-q.y*m[1].x)/det, (m[0].x*q.y-m[0].y*q.x)/det}};
}

glm::mat3x2 centered(glm::mat3x2 m, glm::vec2 logical)
{
    const auto p = m * glm::vec3(logical,1);
    m[2] += glm::floor(p) + glm::vec2(.5f) - p;
    return m;
}

void sample(const frame& f, const char* label, const glm::mat3x2& m, glm::vec2 at, uint32_t color, int tol = 0)
{
    const auto p = locate(m,at).pixel;
    pixel(f,label,p.x,p.y,color,tol);
}

uint32_t gray(double t)
{
    t = std::clamp(t,0.,1.);
    const int byte = static_cast<int>(std::lround(255*(t <= .0031308 ? t*12.92 : 1.055*std::pow(t,1./2.4)-.055)));
    return rgba(byte,byte,byte);
}

void check_gray(const frame& f, const char* label, const glm::mat3x2& m, glm::vec2 at,
    glm::vec2 origin, glm::vec2 extent, const ovg_text_gradient& brush = horizontal)
{
    const auto p = locate(m,at);
    const auto d = extent*(brush.end-brush.start);
    const auto q = p.logical_center-origin-extent*brush.start;
    const double t = glm::dot(q,d)/glm::dot(d,d);
    pixel(f,label,p.pixel.x,p.pixel.y,gray(t),3);
}

void patch_equal(const frame& actual, const frame& control, const char* label,
    int x, int y, int w, int h, int tol = 0)
{
    if (!check(x >= 0 && y >= 0 && x+w <= std::min(actual.width,control.width) &&
        y+h <= std::min(actual.height,control.height), label,"comparison patch in bounds")) return;
    for (int iy = y; iy < y+h; ++iy)
        for (int ix = x; ix < x+w; ++ix)
            if (!pixel(actual,label,ix,iy,control.at(ix,iy),tol)) return;
}

void check_color(probe& p, const fixture& font)
{
    constexpr int size = 200;
    constexpr glm::vec2 origin{32,30};
    constexpr auto start = uint32_t{0xff0000ff}; // opaque straight red
    constexpr auto end = uint32_t{0x00ff0000};   // fully transparent straight blue
    constexpr std::array<ovg_text_gradient_stop,2> transparency{{{0,start},{1,end}}};
    const ovg_text_gradient alpha{{0,0},{1,0},transparency};
    const std::array<ovg_text_gradient_stop,2> insets{{{.3f,rgba(239,8,15)}, {.7f,rgba(12,27,245)}}};
    const ovg_text_gradient pad{{0,0},{1,0},insets};
    const auto center = a_point(origin,size,size);
    const auto matrix = centered(identity,center);
    const auto render = [&](const char* label, frame& f, const ovg_text_gradient* brush,
        uint32_t body = solid, float opacity = 1, bool green = false) {
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options options{.stats = &stats};
        if (!p.render(label,f,[&](scene& s) {
            if (green) s.rect(12,12,275,255,rgba(0,255,0));
            s.matrix(matrix);
            s.opacity(opacity);
            text_st_t t{};
            t.text = "A";
            t.text_len = -1;
            t.pos = origin;
            text_style_t style{};
            style.family = font.family;
            style.fontsize = size;
            style.color = body;
            text_box_rt box{};
            box.baseline = size;
            box.rc.z = size;
            s.draw_text(t,style,box,brush,brush ? &options : nullptr);
        })) return false;
        if (brush) check(stats.gradient_glyphs == 1 && stats.fallback_glyphs == 0,label,"ordinary A uses O3");
        return true;
    };
    frame legacy, bw, trans, green, both, pad_frame;
    if (render("old solid / no brush",legacy,nullptr))
        sample(legacy,"solid negative control",matrix,center,solid,2);
    if (render("black-white midpoint",bw,&horizontal)) {
        sample(bw,"linear-light 188 midpoint (not byte 128 or legacy solid)",matrix,center,rgba(188,188,188),3);
        sample(bw,"A counter stays empty",matrix,a_point(origin,size,size,a_hole),0);
        sample(bw,"opening under crossbar stays empty",matrix,a_point(origin,size,size,a_empty),0);
    }
    if (render("transparent red-blue",trans,&alpha))
        sample(trans,"premultiplied linear interpolation excludes blue",matrix,center,rgba(128,0,0,128),3);
    if (render("transparent red-blue over green",green,&alpha,solid,1,true))
        sample(green,"OVER uses byte-space premultiplication",matrix,center,rgba(128,127,0),3);
    if (render("two extra alpha factors",both,&alpha,(solid & 0xffffffu) | 0x80000000u,.5f,true))
        sample(both,"body alpha and canvas opacity each applied once",matrix,center,rgba(32,223,0),3);
    if (render("interior color stops extend with PAD",pad_frame,&pad)) {
        sample(pad_frame,"PAD before first offset",matrix,a_point(origin,size,size,{200,100}),insets[0].color,2);
        sample(pad_frame,"PAD after last offset",matrix,a_point(origin,size,size,{800,100}),insets[1].color,2);
    }
    const ovg_text_gradient zero{{0,0},{.65f,0},transparency};
    if (render("zero-alpha PAD",trans,&zero))
        sample(trans,"zero-alpha region has no residual RGB",matrix,a_point(origin,size,size,{800,100}),0);
}

void check_layout(probe& p, const fixture& font)
{
    text_st_t t{};
    t.text = "A";
    t.text_len = -1;
    t.pos = {-269.75f,24.875f};
    text_style_t style{};
    style.family = font.family;
    style.fontsize = 240;
    style.color = solid;
    text_box_rt box{};
    box.rc = {0,0,400,135};
    box.text_align.x = 1;
    box.baseline = 180;
    // 240*.6 = 144 advance. -269.75+(400-144) = -13.75, snapped
    // toward zero to -13, not floor -14. The brush starts above the baseline.
    constexpr glm::vec2 aligned{-13,24}, extent{400,135};
    const ovg_text_gradient diagonal{{0,.05f},{.75f,1},black_white};
    const auto middle = a_point(aligned,180,240);
    // At y=100 design units, the left contour is at x=132.14. The selected
    // sample is <1 logical px outside but would be covered after flooring x.
    const auto left_edge = a_point(aligned,180,240,{130,100});
    const auto m = centered(glm::mat3x2({1.25f,.25f},{.25f,.75f},{60,34}),left_edge);
    frame f, bigger;
    const auto draw = [&](scene& s) { s.matrix(m); s.draw_text(t,style,box,&diagonal); };
    if (p.render("right-aligned negative fractional origin / diagonal",f,draw)) {
        check_gray(f,"projection uses 400x135 logical rect, not separately normalized axes",m,middle,aligned,extent,diagonal);
        sample(f,"negative origin truncates toward zero, not floor",m,left_edge,0);
        check_gray(f,"subpixel coverage just inside the transformed outline",m,a_point(aligned,180,240,{151,100}),aligned,extent,diagonal);
        sample(f,"sheared glyph hole",m,a_point(aligned,180,240,a_hole),0);
        if (p.render("resized Vulkan target",bigger,draw,true,false,910,580)) {
            const auto q = locate(m,middle).pixel;
            patch_equal(bigger,f,"resizing FBO does not re-anchor the brush",q.x-3,q.y-3,7,7,1);
        }
    }

    t.pos = {25.875f,29.875f};
    box.text_align = {.5f,.5f};
    box.rc.w = 330;
    style.lineheight = 260;
    // Align each dimension independently before flooring/truncating to int.
    constexpr glm::vec2 centered_origin{153,64};
    if (p.render("center alignment on both axes",f,[&](scene& s) { s.draw_text(t,style,box,&diagonal); }))
        check_gray(f,"center alignment moves shape and brush",identity,a_point(centered_origin,180,240),centered_origin,{400,330},diagonal);

    // The legacy ICU/HarfBuzz shape includes LF in the preceding line. In
    // this fixture LF has the empty .notdef's 1000-unit advance. Line 1
    // therefore spans 72 + 120 = 192 px, line 2 spans 2 * 72 = 144 px, and
    // neither the LF nor its advance adds ink. Both line boxes are 130 px.
    constexpr glm::vec2 shaped_extent{192,260};
    t.text = "A\nAA";
    t.pos = {36,32};
    style.fontsize = 120;
    style.lineheight = 130;
    box.text_align = {};
    box.baseline = 120;
    box.word_wrap = 2;
    vg_text_run_cx legacy_run;
    if (!check(new_text_run(&legacy_run,&t,&style,&box) &&
        legacy_run.extents().width == shaped_extent.x && legacy_run.extents().height == shaped_extent.y,
        "legacy multiline layout", "fixture advances produce 192x260 including the no-ink newline")) return;
    const ovg_text_gradient vertical{{0,0},{0,1},black_white};
    for (bool missing_width : {true,false}) {
        box.rc = missing_width ? glm::ivec4(0,0,0,310) : glm::ivec4(0,0,230,0);
        const auto& brush = missing_width ? horizontal : vertical;
        const char* label = missing_width ? "missing width / longest line / cross-glyph anchor" : "missing height / vertical / cross-line anchor";
        if (!p.render(label,f,[&](scene& s) { s.draw_text(t,style,box,&brush); })) continue;
        const glm::vec2 ex = missing_width ? glm::vec2(shaped_extent.x,310) : glm::vec2(230,shaped_extent.y);
        for (const auto shift : {glm::vec2(0),glm::vec2(0,130),glm::vec2(72,130)})
            check_gray(f,label,identity,a_point(t.pos+shift,120,120),t.pos,ex,brush);
        if (missing_width) {
            // Force the competing 144 px width explicitly. This control is
            // what incorrectly dropping LF from the shaped advance would look like.
            auto control_box = box;
            control_box.rc.z = 144;
            frame control;
            if (p.render("explicit 144px control excludes the newline advance",control,[&](scene& s) {
                s.draw_text(t,style,control_box,&brush);
            })) {
                const auto at = a_point(t.pos+glm::vec2(72,130),120,120);
                check_gray(control,"explicit-width control retains the same ink position",identity,at,t.pos,{144,310});
                const auto q = locate(identity,at).pixel;
                check(channel(control.at(q.x,q.y),0) - channel(f.at(q.x,q.y),0) >= 20,
                    label,"old shaped extent is visibly different from the shorter visible line");
            }
        }
    }
}

void check_scales(probe& p, const fixture& font)
{
    constexpr glm::vec2 origin{48,26};
    for (int dpi : {1,2}) for (int size : {12,32,64,400}) {
        const auto label = "DPI " + std::to_string(dpi) + "x / " + std::to_string(size) + " logical px";
        const auto at = a_point(origin,size,size);
        const auto d = static_cast<float>(dpi);
        const auto m = centered(glm::mat3x2({d,0},{0,d},{.125f,.375f}),at);
        frame f;
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options options{.stats = &stats};
        if (!p.render(label.c_str(),f,[&](scene& s) {
            s.matrix(m);
            s.text(font,"A",size,origin.x,origin.y,solid,&horizontal,&options);
        },true,false,460*dpi,450*dpi)) continue;
        check(stats.gradient_glyphs == 1,label.c_str(),"uses mesh at both DPI settings and every size");
        check_gray(f,label.c_str(),m,at,origin,{float(std::lround(size*.6f)),float(size)});
    }
}

void check_clip(probe& p, const fixture& font)
{
    constexpr glm::vec2 origin{36,32};
    constexpr int size = 240;
    const auto render = [&](const char* label, frame& f, int mode) {
        return p.render(label,f,[&](scene& s) {
#ifndef TEST_VGUI_SDL3
            if (mode == 2) {
                s.cb->reset_clip(s.vg,0);
                s.cb->new_path(s.vg);
                s.cb->move_to(s.vg,74,84);
                s.cb->line_to(s.vg,196,84);
                s.cb->line_to(s.vg,74,293);
                s.cb->close_path(s.vg);
                s.cb->clip(s.vg);
            }
#endif
            if (mode) s.clip(70,79,90,215);
            s.text(font,"A",size,origin.x,origin.y,solid,&horizontal);
            if (mode) {
                s.rect(146,100,31,9,rgba(214,27,159)); // crosses the still-active scissor
                s.rect(108,225,34,9,rgba(17,201,93)); // inside scissor, crosses stencil
                s.unclip();
                s.rect(270,260,15,12,rgba(7,181,233));
            }
        });
    };
    frame unclipped;
    if (!render("unclipped control",unclipped,0)) return;
    check_gray(unclipped,"unclipped crossbar left",identity,{114,209},origin,{144,240});
    check_gray(unclipped,"unclipped crossbar right",identity,{175,209},origin,{144,240});
    frame f;
    if (render("outer scissor",f,1)) {
        pixel(f,"scissor retains same gradient",114,209,unclipped.at(114,209));
        pixel(f,"scissor cuts ink",175,209,0);
        pixel(f,"after O3, subsequent draw inside scissor",151,104,rgba(214,27,159));
        pixel(f,"after O3, subsequent draw outside scissor",169,104,0);
        pixel(f,"after unclip",275,266,rgba(7,181,233));
    }
#ifndef TEST_VGUI_SDL3
    if (render("outer stencil intersected with scissor",f,2)) {
        pixel(f,"inside both clips",114,209,unclipped.at(114,209));
        pixel(f,"inside scissor but outside stencil",148,209,0);
        pixel(f,"clipped follow-on shape remains clipped",138,229,0);
        pixel(f,"follow-on shape inside stencil",109,229,rgba(17,201,93));
        pixel(f,"after clearing both clips",275,266,rgba(7,181,233));
    }
#endif
}

} // namespace

namespace {

void check_o1_mixed(probe& p, const fixture& mixed)
{
    const auto utf8 = std::string("A") + v0 + v1 + cjk;
    constexpr glm::vec2 origin{44,34};
    const ovg_colr_test_options o1_control{};
    for (int size : {64,400}) for (bool fade : {false,true}) {
        const auto label = std::string("O1 mixed atlas/tile / ") + std::to_string(size) + (fade ? " / opacity" : " / opaque");
        const float advance = float(std::lround(size*.6f));
        const auto pen0 = origin + glm::vec2(advance,0);
        const auto pen1 = pen0 + glm::vec2(size,0);
        const auto pen_cjk = pen1 + glm::vec2(size,0);
        const uint32_t body = fade ? (solid & 0xffffffu) | 0x80000000u : solid;
        const int w = static_cast<int>(pen_cjk.x) + size + 24, h = size + 65;
        const auto set_state = [&](scene& s) {
            if (fade) {
                s.rect(12,12,float(w-12),float(h-12),rgba(0,255,0));
                s.opacity(.5f);
            }
        };
        frame control, live;
        if (!p.render("independent O1 color runs",control,[&](scene& s) {
            set_state(s);
            s.text(mixed,v0,size,pen0.x,pen0.y,body);
            s.text(mixed,v1,size,pen1.x,pen1.y,body);
        },false,false,w,h,target_kind::unorm,&o1_control)) continue;
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options options{.stats = &stats};
        if (!p.render(label.c_str(),live,[&](scene& s) {
            set_state(s);
            s.text(mixed,utf8.c_str(),size,origin.x,origin.y,body,&horizontal,&options);
        },true,true,w,h)) continue;
        check(stats.gradient_glyphs == 2 && stats.fallback_glyphs == 0,label.c_str(),
            "only the ordinary A and fallback-face Chinese glyph use O3");
        const auto v0_blue = a_point(pen0,size,size,{500,350});
        const auto v1_green = a_point(pen1,size,size,{500,320});
        if (!fade) {
            sample(control,"O1 v0 blue layer is present",identity,v0_blue,rgba(0,0,255),2);
            sample(control,"O1 v1 green layer is present",identity,v1_green,rgba(0,255,0),2);
            sample(control,"O1 v1 gradient endpoint",identity,a_point(pen1,size,size,{800,100}),rgba(0,0,255),2);
            const glm::vec2 extent{advance+3*size,float(size)};
            check_gray(live,"ordinary A on a COLR face participates",identity,a_point(origin,size,size),origin,extent);
            // DesignerSansSC U+4E2D: a vertical bar [458,537] overlaps
            // the same-winding horizontal bar [248,322] in the 1000-UPM glyf.
            check_gray(live,"CJK fallback with winding magnitude two",identity,a_point(pen_cjk,size,size,{500,285}),origin,extent);
            check_gray(live,"CJK stroke with winding magnitude one",identity,a_point(pen_cjk,size,size,{500,410}),origin,extent);
            sample(live,"CJK enclosed gap is unfilled",identity,a_point(pen_cjk,size,size,{300,455}),0);
        } else {
            const auto q = locate(identity,v0_blue).pixel;
            check(channel(control.at(q.x,q.y),16) >= 24,label.c_str(),"old alpha control visibly keeps the blue palette color");
        }
        // Exclude the intentional A/v0 overlap on the left. Control and mix
        // are rendered in separately marked submissions via the old and new APIs.
        for (const auto pen : {pen0,pen1}) {
            const int x = static_cast<int>(pen.x+.35f*size);
            const int y = static_cast<int>(pen.y+.35f*size);
            patch_equal(live,control,label.c_str(),x,y,size/2,size/2);
        }
    }
}

void check_o2_mixed(probe& p, const fixture& font)
{
    constexpr int size = 400, w = 770, h = 460;
    constexpr glm::vec2 origin{45,28}, emoji_pen{285,28};
    ovg_colr_result published{};
    unsigned layers = 0;
    const ovg_colr_test_options test{.result = &published, .collected_layers = &layers};
    frame control, mixed;
    if (!p.render("independent O2 vector control",control,[&](scene& s) {
        s.text(font,o2_v1,size,emoji_pen.x,emoji_pen.y);
    },true,false,w,h,target_kind::unorm,&test)) return;
    check(published == ovg_colr_result::published && layers == 2,"O2 reference","published both authorized color layers");
    auto utf8 = std::string("A") + o2_v1;
    ovg_text_gradient_stats stats{};
    const ovg_text_gradient_test_options options{.stats = &stats};
    if (!p.render("O2 remains enabled in mixed run",mixed,[&](scene& s) {
        s.text(font,utf8.c_str(),size,origin.x,origin.y,solid,&horizontal,&options);
    },true,true,w,h)) return;
    check(stats.gradient_glyphs == 1 && stats.fallback_glyphs == 0,"O2 mixed run","ordinary A only uses O3");
    check_gray(mixed,"ordinary A remains gradient beside authorized O2 color",identity,a_point(origin,size,size),origin,{640,400});
    // O2's nested translate is (44,66); the interior stop has exact CPAL
    // RGB (128,64,192), and the cutout here exposes the earlier red layer.
    const auto accent = a_point(emoji_pen,size,size,{594,316});
    const auto hole = a_point(emoji_pen,size,size,{554,406});
    sample(control,"O2 nested gradient and color",identity,accent,rgba(128,64,192),3);
    sample(control,"O2 hole exposes red underlay",identity,hole,rgba(255,0,0));
    patch_equal(mixed,control,"O3 leaves O2 output byte-for-byte unchanged",430,225,205,170);
}

void check_advance_and_overlap(probe& p, const fixture& font, const fixture& spaces)
{
    constexpr glm::vec2 origin{40,34};
    frame f;
    ovg_text_gradient_stats stats{};
    const ovg_text_gradient_test_options options{.stats = &stats};
    if (p.render("two advance-only spaces",f,[&](scene& s) {
        s.text(spaces,"A  A",64,origin.x,origin.y,solid,&horizontal,&options);
    })) {
        // O1 A: hmtx 600/1000 -> 38 px, DejaVu space: 651/2048 -> 20 px.
        check(stats.gradient_glyphs == 2 && stats.fallback_glyphs == 0,"spaces","no-ink glyphs do not consume mesh or failure slots");
        check_gray(f,"first A before spaces",identity,a_point(origin,64,64),origin,{116,64});
        sample(f,"logical gap between shaped advances",identity,origin+glm::vec2(63,47),0);
        check_gray(f,"second A advances across both spaces",identity,a_point(origin+glm::vec2(78,0),64,64),origin,{116,64});
    }

    const auto adjacent = std::string("A") + v1;
    if (p.render("natural horizontal overlap",f,[&](scene& s) {
        s.text(font,adjacent.c_str(),400,origin.x,origin.y,solid,&horizontal);
    })) {
        sample(f,"later color glyph covers gradient ink at inherited order",identity,
            a_point(origin,400,400,{760,70}),rgba(255,0,0));
        check_gray(f,"A remains gradient outside the overlap",identity,a_point(origin,400,400),origin,{640,400});
    }
    for (bool color_last : {false,true}) {
        // Distinct line origins only one pixel apart. Reverse the order in one
        // invocation without relying on separate add_text submissions to order it.
        const auto utf8 = color_last ? std::string("A\n")+v1 : std::string(v1)+"\nA";
        const char* label = color_last ? "overlap color last" : "overlap ordinary gradient last";
        if (!p.render(label,f,[&](scene& s) {
            text_st_t t{};
            t.text = utf8.c_str();
            t.text_len = -1;
            t.pos = origin;
            text_style_t style{};
            style.family = font.family;
            style.fontsize = 400;
            style.lineheight = 1;
            style.color = solid;
            text_box_rt box{};
            box.baseline = 400;
            box.rc.z = 400; // Isolate draw order from differences in the two lines' advances.
            box.word_wrap = 2;
            s.draw_text(t,style,box,&horizontal);
        })) continue;
        const auto at = a_point(origin,400,400,{200,100});
        if (color_last) sample(f,label,identity,at,rgba(255,0,0));
        else check_gray(f,label,identity,at,origin,{400,2});
    }
}

void check_brush_bounds(probe& p, const fixture& font)
{
    constexpr glm::vec2 origin{50,34};
    constexpr int size = 300;
    const auto at = a_point(origin,size,size);
    frame legacy;
    if (!p.render("old body and layout control",legacy,[&](scene& s) {
        s.text(font,"AA",size,origin.x,origin.y);
    })) return;
    sample(legacy,"legacy ordinary body on first glyph",identity,at,solid,1);
    sample(legacy,"legacy layout on second glyph",identity,at+glm::vec2(180,0),solid,1);
    std::array<ovg_text_gradient_stop,33> stops;
    for (size_t i = 0; i < stops.size(); ++i) stops[i] = {float(i)/32,rgba(225,11,200)};
    const std::array<ovg_text_gradient_stop,2> coincident{{{.3f,0xff000000},{.3f,0xffffffff}}};
    const std::array<ovg_text_gradient_stop,2> backwards{{{.8f,0xff000000},{.2f,0xffffffff}}};
    const std::array<ovg_text_gradient_stop,2> outside{{{-.1f,0xff000000},{1.1f,0xffffffff}}};
    const auto nan = (std::numeric_limits<float>::quiet_NaN)();
    const std::array<ovg_text_gradient_stop,2> nonfinite{{{0,0xff000000},{nan,0xffffffff}}};
    struct invalid_case { const char* label; ovg_text_gradient brush; };
    const invalid_case cases[] = {
        {"explicit null brush",{{0,0},{1,0},{}}},
        {"zero stops",{{0,0},{1,0},{}}},
        {"one stop",{{0,0},{1,0},std::span(stops).first(1)}},
        {"33 stops are rejected, not truncated",{{0,0},{1,0},stops}},
        {"equal offsets",{{0,0},{1,0},coincident}},
        {"unsorted offsets",{{0,0},{1,0},backwards}},
        {"out-of-range offsets",{{0,0},{1,0},outside}},
        {"nonfinite offset",{{0,0},{1,0},nonfinite}},
        {"nonfinite endpoint",{{0,0},{nan,1},black_white}},
        {"outside endpoint",{{0,-.2f},{1,0},black_white}},
        {"coincident endpoints",{{.3f,.1f},{.3f,.1f},black_white}},
    };
    for (const auto& tc : cases) {
        const auto* brush = &tc == &cases[0] ? nullptr : &tc.brush;
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options options{.stats = &stats};
        frame f;
        if (!p.render(tc.label,f,[&](scene& s) { s.text(font,"AA",size,origin.x,origin.y,solid,brush,&options); })) continue;
        check(stats.gradient_glyphs == 0,tc.label,"no O3 commands");
        patch_equal(f,legacy,tc.label,40,35,470,320);
    }
    frame max;
    const ovg_text_gradient accepted{{0,0},{1,0},std::span(stops).first(32)};
    if (p.render("32 ordered stops accepted",max,[&](scene& s) {
        s.text(font,"AA",size,origin.x,origin.y,solid,&accepted);
    })) sample(max,"max-stop brush, not solid fallback",identity,at,stops[0].color,2);
}

void check_targets(probe& p, const fixture& font)
{
    bool drawn = false;
    const auto must_not_draw = [](void* user, rvg_t*) { *static_cast<bool*>(user) = true; };
    vg_fbo_t unbound{};
    for (auto* missing : {static_cast<vg_fbo_t*>(nullptr),&unbound}) {
        drawn = false;
        const bool submitted = render_gradient(p.canvas,missing,true,must_not_draw,&drawn,false,nullptr,nullptr);
        check(!submitted && !drawn,"no valid target","wrapper reports no submission without consuming draw callback");
    }
    constexpr glm::vec2 origin{42,27};
    constexpr int size = 300;
    const auto at = a_point(origin,size,size);
    const auto hole = a_point(origin,size,size,a_hole);
    const auto draw_both = [&](scene& s, const ovg_text_gradient* brush, const ovg_text_gradient_test_options* opts) {
        s.text(font,"A",size,origin.x,origin.y,solid,brush,opts);
        s.text(font,v0,64,420,115,solid,brush);
    };
    frame warmed;
    const ovg_colr_test_options legacy_options{};
    if (!p.render("warm the legacy atlas before changing renderer",warmed,[&](scene& s) {
        draw_both(s,nullptr,nullptr);
    },false,false,640,420,target_kind::unorm,&legacy_options)) return;
    sample(warmed,"warm legacy atlas hole",identity,hole,0);
    pixel(warmed,"warm legacy atlas colored glyph",450,157,0xffff0000u);
    struct tc { const char* label; target_kind target; bool byte_blend; };
    const tc targets[] = {{"linear-byte contract disabled",target_kind::unorm,false},
        {"actual sRGB attachment",target_kind::srgb,true},
        {"actual 4x attachment and resolve",target_kind::msaa4,true}};
    for (const auto& tc : targets) {
        frame legacy, fallback;
        if (!p.render("same-target legacy pixel",legacy,[&](scene& s) {
            s.rect(415,40,20,20,solid);
            draw_both(s,nullptr,nullptr);
        },tc.byte_blend,false,640,420,tc.target)) continue;
        const auto same_solid = legacy.at(425,50);
        check(channel(same_solid,24) == 255 && channel(same_solid,8) > channel(same_solid,0),tc.label,"legacy control renders non-gray solid");
        sample(legacy,tc.label,identity,at,same_solid,2);
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options options{.stats = &stats};
        if (!p.render(tc.label,fallback,[&](scene& s) {
            draw_both(s,&horizontal,&options);
        },tc.byte_blend,false,640,420,tc.target)) continue;
        check(stats.gradient_glyphs == 0,tc.label,"unsupported O3 target does not encode O3");
        sample(fallback,tc.label,identity,at,same_solid,2);
        sample(fallback,"target switch preserves the atlas glyph counter",identity,hole,0);
        pixel(fallback,"target switch preserves small COLRv0 blue layer",450,157,0xffff0000u,1);
        patch_equal(fallback,legacy,tc.label,55,105,290,220);
    }
    frame recovery;
    if (p.render("same brush after switching back to supported target",recovery,[&](scene& s) {
        draw_both(s,&horizontal,nullptr);
    })) {
        check_gray(recovery,"same brush recovers on a compatible FBO",identity,at,origin,{180,300});
        pixel(recovery,"small COLRv0 keeps its atlas across a second context rebuild",450,157,0xffff0000u,1);
    }
}

void check_atlas_revision(probe& p)
{
    const fixture cold;
    constexpr auto label = "adding a glyph invalidates only this atlas revision";
    if (!check(cold.valid(),label,"load a fresh font cache")) return;
    frame warm, updated;
    if (!p.render(label,warm,[&](scene& s) { s.text(cold,"A",64,32,45); })) return;
    const auto crossbar = glm::ivec2(a_point({32,45},64,64));
    pixel(warm,label,crossbar.x,crossbar.y,solid);
    if (!check(cold.cache->image_cache._data.size() == 1,label,"cold glyph uses one page")) return;
    auto* page = cold.cache->image_cache._data.front();
    const auto source = ovg::retain_atlas_page(cold.cache->image_cache,page);
    if (!check(source.changes != nullptr,label,"cold page has a write journal")) return;
    struct request {
        probe& p;
        const fixture& font;
        vg_image_t* page;
        const ovg::atlas_page_ref& source;
        uint64_t before;
        bool inspected = false;
    } req{p,cold,page,source,source.changes->revision()};
    const bool accepted = ovg_encode_text_gradient_frame(p.canvas,&p.fbo,true,false,
        [](void* user, rvg_t* vg) {
            const auto& r = *static_cast<const request*>(user);
            scene s{r.p.cb,vg};
            s.text(r.font,"A",64,32,45); // Registers the retained page before its next write.
            s.text(r.font,v0,64,150,45,solid,&horizontal);
        }, [](void* user, ovg_draw_data_t&) {
            auto& r = *static_cast<request*>(user);
            ovg_scoped_atlas atlas{};
            r.inspected = ovg_get_scoped_atlas(r.p.canvas,r.page,atlas) &&
                atlas.owner.lock() == r.source.image && atlas.revision == r.before+1 &&
                atlas.changes == r.source.changes && atlas.changes->region_since(r.before,atlas.revision).has_value();
            return r.inspected; // Inspect handoff only; no Vulkan copy or draw.
        },&req);
    if (!check(accepted && req.inspected,label,"consumer sees the current revision and write after first page registration")) return;
    ovg_scoped_atlas outside{};
    check(!ovg_get_scoped_atlas(p.canvas,page,outside),label,"the private handoff is unavailable outside the frame");

    if (!p.render(label,updated,[&](scene& s) {
        s.text(cold,"A",64,32,45);
        // The metadata-only frame did not upload. Vulkan must refresh the old page.
        s.text(cold,v0,64,150,45,solid,&horizontal);
    })) return;
    pixel(updated,label,crossbar.x,crossbar.y,solid);
    pixel(updated,label,182,84,0xffff0000u);
}

void check_cff_fallback(probe& p, const fixture& cff)
{
    constexpr glm::vec2 origin{38,26};
    constexpr int size = 310;
    frame old, live;
    ovg_text_gradient_stats stats{};
    const ovg_text_gradient_test_options options{.stats = &stats};
    if (p.render("legacy CFF control",old,[&](scene& s) { s.text(cff,"A",size,origin.x,origin.y); }) &&
        p.render("CFF is not a supported O3 outline",live,[&](scene& s) {
            s.text(cff,"A",size,origin.x,origin.y,solid,&horizontal,&options);
        })) {
        check(stats.gradient_glyphs == 0,"CFF fallback","never admits the legacy vector command as TrueType proof");
        sample(old,"CFF control is visible",identity,a_point(origin,size,size),solid,2);
        patch_equal(live,old,"CFF still draws the stock solid body",35,90,295,250);
    }
}

void check_atlas_gradient(probe& p)
{
    const fixture font(o1_file,OVG_TEXT_GRADIENT_FONT_DIR "/DejaVuSans.ttf");
    constexpr auto label = "private grayscale atlas gradient";
    if (!check(font.valid(),label,"load a fresh font cache")) return;
    constexpr int size = 43;
    constexpr glm::vec2 origin{55,42}, extent{160,90};
    // Keep all queried physical centers away from exact nearest-texel ties.
    const glm::mat3x2 m{{1.75f,.25f},{.125f,1.5f},{13.265625f,5.578125f}};
    constexpr std::array<ovg_text_gradient_stop,2> stops{{{0,0xff0000ff},{1,0x00ff0000}}};
    const ovg_text_gradient atlas{{.15f,.2f},{.65f,.75f},stops,true};
    const auto text = [&](scene& s, const ovg_text_gradient* brush, uint32_t color,
                          const ovg_text_gradient_test_options* options) {
        text_st_t t{};
        // Leave a gap so applying opacity per glyph can be checked against
        // the white coverage of one glyph at each pixel, not a composite mask.
        t.text = "A  A"; t.text_len = -1; t.pos = origin;
        text_style_t st{};
        st.family = font.family; st.fontsize = size; st.color = color;
        text_box_rt box{};
        box.rc.z = extent.x; box.rc.w = extent.y; box.baseline = size;
        s.draw_text(t,st,box,brush,options);
    };
    ovg_text_gradient_stats stats{};
    const ovg_text_gradient_test_options options{.stats=&stats};
    const auto mask = [&](frame& out, int clip = 0, bool poison_rgb = false) {
        if (!p.render(label,out,[&](scene& s) {
#ifndef TEST_VGUI_SDL3
            if (clip == 2) {
                s.cb->reset_clip(s.vg,0);
                s.cb->new_path(s.vg);
                s.cb->rectangle(s.vg,125,60,25,155);
                s.cb->clip(s.vg);
            }
#endif
            if (clip) s.clip(134,65,32,150);
            s.matrix(m);
            s.opacity(.75f);
            text(s,&atlas,0xc0ffffffu,&options);
            if (poison_rgb) {
                // Fresh cache: alter RGB before its first descriptor is consumed
                // so alpha-only and the otherwise identical red channel differ.
                for (auto* page : font.cache->image_cache._data)
                    for (int y = 0; y < page->height; ++y)
                        for (int x = 0; x < page->width; ++x)
                            page->data[y*(page->stride/4)+x] &= 0xff000000u;
            }
        })) return false;
        return check(stats.atlas_glyphs == 2 && stats.gradient_glyphs == 0 && !stats.fallback_glyphs,label,
            "both glyphs use atlas quads, not an O3 mesh or the ordinary solid body");
    };
    frame cold, hot, coverage;
    if (!mask(cold,0,true) || !mask(hot) ||
        !p.render(label,coverage,[&](scene& s) { text(s,nullptr,0xffffffffu,nullptr); })) return;
    patch_equal(hot,cold,"atlas-only warm and cold pixels agree",85,70,207,125);

    const auto d = extent*(atlas.end-atlas.start);
    const glm::mat3 inv = glm::inverse(glm::mat3(m));
    unsigned edges = 0, interior = 0, second_ink = 0;
    for (int y = 70; y < 195; ++y) for (int x = 85; x < 292; ++x) {
        const auto xy = glm::vec2(inv*glm::vec3(x+.5f,y+.5f,1));
        // Legacy raster text uses the geometry projection. Read its identity
        // draw as the glyph mask, then nearest-sample it in the inverse affine.
        const auto texel = glm::ivec2(glm::floor(xy));
        const double a = channel(coverage.at(texel.x,texel.y),24)/255.;
        const auto q = xy - origin - extent*atlas.start;
        const double t = std::clamp(double(glm::dot(q,d))/glm::dot(d,d),0.,1.);
        const int pm = static_cast<int>(std::lround(a*(1-t)*192*.75));
        if (a > .12 && a < .88 && pm > 5) ++edges;
        if (a == 1 && pm > 5) ++interior;
        if (xy.x > origin.x + 43 && pm > 5) ++second_ink;
        if (!pixel(cold,label,x,y,rgba(pm,0,0,pm),2)) return;
    }
    check(edges >= 6 && interior >= 12,label,"contains interior and partially covered pixels, not just binary geometry");
    check(second_ink >= 12,label,"second glyph tests the same paragraph gradient at its own position");
    for (int clip = 1; clip <=
#ifdef TEST_VGUI_SDL3
        1
#else
        2
#endif
        ; ++clip) {
        frame clipped;
        if (!mask(clipped,clip)) return;
        unsigned kept = 0, dropped = 0;
        for (int y = 70; y < 195; ++y) for (int x = 85; x < 292; ++x) {
            const bool visible = x >= 134 && x < (clip == 2 ? 150 : 166);
            const auto expected = visible ? cold.at(x,y) : 0u;
            if (cold.at(x,y)) ++(visible ? kept : dropped);
            if (!pixel(clipped,label,x,y,expected)) return;
        }
        check(kept && dropped,label,"scissor keeps some atlas ink and rejects other ink");
    }
}

void check_atlas_fallbacks(probe& p, const fixture& font)
{
    constexpr auto label = "atlas fit, LCD and color qualification";
    const fixture lcd(OVG_TEXT_GRADIENT_FONT_DIR "/DejaVuSans.ttf");
    if (!check(lcd.valid(),label,"load LCD fixture")) return;
    auto atlas = horizontal;
    atlas.prefer_atlas_alpha = true;
    ovg_text_gradient_stats stats{};
    const ovg_text_gradient_test_options options{.stats=&stats};
    const auto render = [&](frame& f, const fixture& face, const char* str, int ppem, int lcd_cutoff,
                            const ovg_text_gradient& brush) {
        return p.render(label,f,[&](scene& s) {
            text_st_t t{};
            t.text = str; t.text_len = -1; t.pos = {51,53};
            text_style_t st{};
            st.family = face.family; st.fontsize = float(ppem); st.color = solid; st.min_subpixel = lcd_cutoff;
            text_box_rt box{};
            box.baseline = ppem;
            s.draw_text(t,st,box,&brush,&options);
        });
    };
    frame selected, old;
    if (render(selected,font,"A",129,0,atlas)) {
        check(!stats.atlas_glyphs && stats.gradient_glyphs == 1,label,"large ppem still draws a mesh");
        if (render(old,font,"A",129,0,horizontal))
            patch_equal(selected,old,"large ppem remains on its O3 mesh",40,48,150,138);
    }
    if (render(selected,lcd,"A",24,0,atlas)) {
        check(stats.atlas_glyphs == 1,label,"prewarm the same face, glyph and ppem in the grayscale cache");
    }
    if (render(selected,lcd,"A",24,32,atlas)) {
        check(!lcd.cache->_sub_glyph_cache.empty() && !stats.atlas_glyphs && stats.gradient_glyphs == 1,
            label,"actual LCD cache entry does not qualify");
        if (render(old,lcd,"A",24,32,horizontal))
            patch_equal(selected,old,"LCD request retains the old O3 path",40,48,40,40);
    }
    const auto mixed = std::string("A")+v0;
    if (render(selected,font,mixed.c_str(),64,0,atlas)) {
        check(stats.atlas_glyphs == 1 && !stats.gradient_glyphs,label,"same face: A selects the atlas, COLRv0 stays colored");
        if (render(old,font,mixed.c_str(),64,0,horizontal)) {
            // The O1 fixture's colored glyph is well past the preceding A.
            pixel(old,label,121,87,0xffff0000u);
            patch_equal(selected,old,"color island remains byte-identical beside a masked A",112,62,38,57);
        }
    }
}

void check_atlas_batches(probe& p)
{
    const fixture font, mesh_fallback(o1_file,OVG_TEXT_GRADIENT_FONT_DIR "/DejaVuSans.ttf"),
        pages(OVG_TEXT_GRADIENT_FONT_DIR "/DejaVuSans.ttf");
    if (!check(font.valid() && mesh_fallback.valid() && pages.valid(),"atlas batch fixtures","load fonts")) return;
    // At 100 px the O1 A fits this raster limit, but the DejaVu W does not.
    mesh_fallback.cache->max_raster_size = 82;
    // At 64 px each of DejaVu A and B fits alone, but not together.
    pages.cache->image_cache.resize(70,80);
    constexpr std::array<ovg_text_gradient_stop,2> green_stops{{{0,0x8000ff00},{1,0x8000ffff}}};
    constexpr std::array<ovg_text_gradient_stop,2> blue_stops{{{0,0x80ff0000},{1,0x80ff00ff}}};
    const ovg_text_gradient green{{0,0},{1,0},green_stops,true};
    const ovg_text_gradient blue{{0,0},{1,0},blue_stops,true};
    const auto shaped_commands = [](const fixture& face, const char* str, int ppem) {
        text_st_t text{};
        text.text = str;
        text.text_len = -1;
        text_style_t style{};
        style.family = face.family;
        style.fontsize = float(ppem);
        text_box_rt box{};
        vg_text_run_cx run;
        text_draw_list list;
        if (new_text_run(&run,&text,&style,&box))
            run.populate_draw_list(list,0,ppem,solid,vg_text_run_cx::COLOR_BODY);
        return list.cmds;
    };
    const auto compare = [&](const char* label, size_t want_draws, size_t want_glyphs, frame& live, auto draw) {
        frame split;
        const auto render = [&](frame& out, bool separate, size_t expected_draws) {
            ovg_text_atlas_draw_counts masks{};
            if (!p.render(label,out,[&](scene& s) {
                ovg_text_gradient_test_options options{.split_atlas_batches=separate};
                draw(s,options);
            },true,false,640,420,target_kind::unorm,nullptr,&masks)) return false;
            std::printf("%s / %s / %s: %zu mask draws, %zu indices\n",backend,label,
                separate ? "split" : "batched",masks.draws,masks.indices);
            check(masks.draws == expected_draws && masks.indices == want_glyphs*6,label,
                "real backend draw count and six submitted indices per mask glyph");
            return true;
        };
        if (!render(live,false,want_draws) || !render(split,true,want_glyphs)) return false;
        patch_equal(live,split,label,0,20,live.width,live.height-20);
        return true;
    };

    frame adjacent, mixed, masks_only, fallback, empty_fallback, paged, paints, reversed;
    if (compare("six adjacent masks (with overlapping glyphs)",1,6,adjacent,[&](scene& s, const auto& options) {
        s.text(font,"AAAAAA",64,48,50,solid,&green,&options);
    })) {
        // Two 50%-alpha feet overlap here; a single quad cannot reach this alpha.
        check(channel(adjacent.at(98,108),24) > 160,"adjacent overlap","applies OVER once per covering glyph");
    }

    const auto mixed_text = std::string("AA")+v0+"AA";
    if (compare("COLRv0 between same-page masks",2,4,mixed,[&](scene& s, const auto& options) {
        s.text(font,mixed_text.c_str(),64,48,50,solid,&green,&options);
    }) && p.render("leading masks without emoji",masks_only,[&](scene& s) {
        s.text(font,"AA",64,48,50,solid,&green);
    })) {
        check(font.cache->image_cache._data.size() == 1,"COLRv0 overlap","color and masks share one atlas page");
        // The second A's right foot lies under the red emoji rectangle here.
        check(channel(masks_only.at(134,108),8) > 64,"COLRv0 overlap","leading mask actually covers the shared pixel");
        pixel(mixed,"COLRv0 draws red over the preceding A",134,108,rgba(255,0,0));
    }

    if (compare("O3 mesh fallback between masks",2,4,fallback,[&](scene& s, auto options) {
        ovg_text_gradient_stats stats{};
        options.stats = &stats;
        s.text(mesh_fallback,"AAWAA",100,48,50,solid,&green,&options);
        check(stats.atlas_glyphs == 4 && stats.gradient_glyphs == 1 && !stats.fallback_glyphs,
            "O3 mesh fallback","only the middle W uses the old mesh path");
    })) {
        // This strip is after the second A's right edge (x=198) and before
        // the next A's pen (x=267); no other glyph can satisfy this check.
        unsigned middle_ink = 0;
        for (int y = 75; y < 150; ++y)
            for (int x = 200; x < 260; ++x)
                if (channel(fallback.at(x,y),24) > 64) ++middle_ink;
        check(middle_ink > 0,"O3 mesh fallback","middle glyph contributes visible ink");
    }

    constexpr auto empty_label = "no-triangle fallback between same-page masks";
    const auto empty_commands = shaped_commands(mesh_fallback,"AWA",100);
    if (check(empty_commands.size() == 3 && empty_commands[0].type == glyph_draw_cmd::RASTER &&
        empty_commands[1].type == glyph_draw_cmd::VECTOR && empty_commands[2].type == glyph_draw_cmd::RASTER &&
        empty_commands[0].entry->atlas_img == empty_commands[2].entry->atlas_img &&
        empty_commands[1].entry->path_data && empty_commands[1].entry->path_size,empty_label,
        "the middle shaped command is a vector between same-page raster glyphs")) {
        // Leave the cached outline pointer and shaping intact so W still
        // reaches VECTOR, but make its fallback fill produce no triangles.
        struct empty_outline {
            glyph_atlas_entry& entry;
            size_t size = entry.path_size;
            ~empty_outline() { entry.path_size = size; }
        } restore{*empty_commands[1].entry};
        restore.entry.path_size = 0;
        if (compare(empty_label,2,2,empty_fallback,[&](scene& s, const auto& options) {
            s.text(mesh_fallback,"AWA",100,48,50,solid,&green,&options);
        })) {
            pixel(empty_fallback,empty_label,160,115,0); // In W's advance but outside either A.
        }
    }

    const auto page_commands = shaped_commands(pages,"AABBAA",64);
    if (check(page_commands.size() == 6,"atlas page A-B-A","six shaped draw commands")) {
        const auto* a = page_commands[0].entry->atlas_img;
        const auto* b = page_commands[2].entry->atlas_img;
        check(a && b && a != b && page_commands[1].entry->atlas_img == a &&
            page_commands[3].entry->atlas_img == b && page_commands[4].entry->atlas_img == a &&
            page_commands[5].entry->atlas_img == a,"atlas page A-B-A","shaped page order is A,A,B,B,A,A");
    }
    if (compare("atlas page A-B-A",3,6,paged,[&](scene& s, const auto& options) {
        s.text(pages,"AABBAA",64,48,50,solid,&green,&options);
    })) {
        check(channel(paged.at(68,74),24) > 64 && channel(paged.at(156,90),24) > 64 &&
            channel(paged.at(244,74),24) > 64,"atlas page A-B-A","each of the three runs contributes visible ink");
    }

    const auto two_paints = [&](scene& s, const auto& options, bool reverse) {
        s.text(font,"AA",64,48,50,solid,reverse ? &blue : &green,&options);
        s.text(font,"AA",64,48,50,solid,reverse ? &green : &blue,&options);
    };
    if (compare("two brushes over the same glyphs",2,4,paints,[&](scene& s, const auto& options) {
        two_paints(s,options,false);
    }) && p.render("reversed brush order",reversed,[&](scene& s) {
        two_paints(s,ovg_text_gradient_test_options{},true);
    })) {
        const auto front = paints.at(80,98), back = reversed.at(80,98);
        check(channel(front,16) > channel(back,16)+40 && channel(back,8) > channel(front,8)+40,
            "brush overlap","swapping calls changes which color dominates the shared pixel");
    }
}

void check_atlas_upload_abort(probe& p)
{
    const fixture font;
    constexpr auto label = "missing required atlas cancels the private frame";
    if (!check(font.valid(),label,"load a cold atlas")) return;
    auto brush = horizontal;
    brush.prefer_atlas_alpha = true;
    frame before, after;
    const auto draw = [&](scene& s) {
        s.text(font,"A",64,100,120,solid,&brush);
        s.text(font,v1,400,205,24); // cold O1 tile must not be poisoned by the cancelled mask
    };
    if (!p.render(label,before,[](scene&) {},true,false,670,460)) return;
    struct request { probe& p; const fixture& font; const decltype(draw)& draw_mask; bool poisoned{}; } req{p,font,draw};
    ovg_text_atlas_draw_counts masks{};
    const bool submitted = render_gradient(p.canvas,&p.fbo,true,[](void* user, rvg_t* vg) {
        auto& r = *static_cast<request*>(user);
        scene s{r.p.cb,vg};
        r.draw_mask(s);
        if (!r.font.cache->image_cache._data.empty()) {
            auto* page = r.font.cache->image_cache._data.front();
            vg_image_desc_t broken{};
            broken.width = page->width; broken.height = page->height;
            broken.stride = page->stride; broken.format = VG_FORMAT_BGRA8;
            broken.idx = ovg_scoped_atlas_tag; // Missing CPU pixels: stage cannot produce a required binding.
            s.cb->image_update(vg,page,&broken);
            r.poisoned = true;
        }
    },&req,false,&masks,nullptr);
    if (!check(req.poisoned && !submitted && std::string(SDL_GetError()).find("coverage atlas page") != std::string::npos,
            label,"upload refusal rejects the frame instead of sampling white or clearing the target")) return;
    check(!masks.draws && !masks.indices,label,"cancelled upload never reaches a mask draw");
    if (check(p.read(after,before.width,before.height),label,"read target after cancellation"))
        check(after.pixels == before.pixels,label,"cancelled frame does not touch target pixels");
    if (p.render(label,after,draw,true,false,670,460)) {
        check(after.at(132,168) != 0,label,"next frame registers and draws the page normally");
        pixel(after,label,405,296,rgba(0,255,0),2);
    }
}

#include "ovg_text_gradient_gpu_atlas.h"

} // namespace

int main()
{
    fixture primary, mixed(o1_file,cjk_file), o2(o2_file),
        spaces(o1_file,OVG_TEXT_GRADIENT_FONT_DIR "/DejaVuSans.ttf"),
        cff(OVG_COLR_FIXTURE_DIR "/gpu-cff-fallback.otf");
    if (!check(primary.valid() && mixed.valid() && o2.valid() && spaces.valid() && cff.valid(),
        "font fixtures","load the fixed O1/O2, CJK, spaces and CFF faces")) return 1;
    probe p;
    if (!p.open()) return 1;
    std::printf("%s SDL GPU driver: %s\n",backend,SDL_GetGPUDeviceDriver(p.gpu));
    check_color(p,primary);
    check_layout(p,primary);
    check_scales(p,primary);
    check_clip(p,primary);
    check_o1_mixed(p,mixed);
    check_o2_mixed(p,o2);
    check_advance_and_overlap(p,primary,spaces);
    check_brush_bounds(p,primary);
    check_cff_fallback(p,cff);
    check_targets(p,primary);
    check_atlas_revision(p);
    check_state(p,primary);
    check_atlas_gradient(p);
    check_atlas_fallbacks(p,primary);
    check_atlas_batches(p);
    check_atlas_upload_abort(p);
    check_atlas_partial_upload(p);
    if (!failures) std::printf("PASS %s Vulkan text gradient pixel acceptance\n",backend);
    return failures ? 1 : 0;
}
