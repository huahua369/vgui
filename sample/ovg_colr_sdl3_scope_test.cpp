// O2.2: observe the production SDL3 wrappers before submission; no pixel readback.
#include <glm/glm.hpp>
#ifdef TEST_VGUI_SDL3
#include <vgui/backend/vgui_renderer_sdl3.h>
#else
#include "ovg_renderer_sdl3.h"
#endif
#include "ovg.h"
#include "ovg_colr.h"
#include "ovg_colr_sdl3.h"
#include "ovg_color_glyph.h"
#include "ovg_fonts.h"
#include "vulkan_test_device.h"

#include <cstdio>
#include <fstream>
#include <limits>
#include <memory>
#include <vector>

namespace {

constexpr int width = 704, height = 464;
constexpr int large_px = 400, small_px = 64;
constexpr char colrv1[] = "\xf0\x9f\x98\x84";
constexpr uint32_t body = 0xff29c1e1;
constexpr glm::ivec4 clip_rect{35, 47, 270, 333};
constexpr auto unorm = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
constexpr auto srgb = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;

#ifdef TEST_VGUI_SDL3
constexpr char backend[] = "VGUI";
using backend_device = vgpu_device_t;
using backend_ctx = vgpu_ctx_t;
constexpr auto render_scope = vgpu_colr_render_sdl3;
constexpr auto color_texture = vgpu_fbo_color_texture;
constexpr auto destroy_fbo = vgpu_destroy_fbo;
#else
constexpr char backend[] = "OVG";
using backend_device = ovg_device_t;
using backend_ctx = ovg_ctx_t;
constexpr auto render_scope = ovg_colr_render_sdl3;
constexpr auto color_texture = ovg_fbo_color_texture;
constexpr auto destroy_fbo = free_vgfbo_sdl3;
#endif

int failures = 0;

bool check(bool pass, const char* scenario, const char* detail)
{
    if (!pass) {
        std::fprintf(stderr, "FAIL %s / %s: %s\n", backend, scenario, detail);
        ++failures;
    }
    return pass;
}

struct gpu_targets {
    SDL_GPUDevice* gpu = nullptr;
    backend_device* device = nullptr;
    backend_ctx* unorm_ctx = nullptr;
    backend_ctx* srgb_ctx = nullptr;
    vg_fbo_t linear{}, encoded{}, disposable{};
#ifdef TEST_VGUI_SDL3
    vg_fbo_t alternate_pipeline{};
#endif

    bool create()
    {
        if (!SDL_Init(SDL_INIT_VIDEO)) return false;
        gpu = create_offscreen_vulkan_device(false);
        if (!gpu) return false;
#ifdef TEST_VGUI_SDL3
        device = vgpu_create_device(gpu);
        if (device) {
            unorm_ctx = vgpu_create_context(device, unorm, SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_SAMPLECOUNT_1);
            srgb_ctx = vgpu_create_context(device, srgb, SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_SAMPLECOUNT_1);
        }
        if (!unorm_ctx || !srgb_ctx) return false;
        linear = vgpu_create_fbo(unorm_ctx, width, height, nullptr, 0, unorm, 1);
        encoded = vgpu_create_fbo(unorm_ctx, width, height, nullptr, 0, srgb, 1);
        disposable = vgpu_create_fbo(unorm_ctx, width, height, nullptr, 0, unorm, 1);
        alternate_pipeline = vgpu_create_fbo(srgb_ctx, width, height, nullptr, 0, unorm, 1);
        if (linear.ctx != unorm_ctx || encoded.ctx != unorm_ctx || disposable.ctx != unorm_ctx ||
            vgpu_color_format(unorm_ctx) != unorm || vgpu_fbo_color_format(&linear) != unorm ||
            vgpu_fbo_color_format(&encoded) != srgb || alternate_pipeline.ctx != srgb_ctx ||
            vgpu_color_format(srgb_ctx) != srgb || vgpu_fbo_color_format(&alternate_pipeline) != unorm ||
            !color_texture(&alternate_pipeline)) return false;
#else
        constexpr auto depth_usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
        const auto supports = [this](SDL_GPUTextureFormat format) {
            return SDL_GPUTextureSupportsFormat(gpu, format, SDL_GPU_TEXTURETYPE_2D, depth_usage);
        };
        auto depth = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
        if (!supports(depth)) depth = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
        if (!supports(depth)) return false;
        device = new_sdl3gpu_device(gpu);
        if (device) {
            unorm_ctx = new_ovgctx_sdl3(device, unorm, depth, SDL_GPU_SAMPLECOUNT_1);
            srgb_ctx = new_ovgctx_sdl3(device, srgb, depth, SDL_GPU_SAMPLECOUNT_1);
        }
        if (!unorm_ctx || !srgb_ctx) return false;
        linear = new_vgfbo_sdl3(unorm_ctx, width, height);
        encoded = new_vgfbo_sdl3(srgb_ctx, width, height);
        disposable = new_vgfbo_sdl3(unorm_ctx, width, height);
        if (!linear.depthStencilTex || !encoded.depthStencilTex || !disposable.depthStencilTex) return false;
#endif
        auto* a = color_texture(&linear);
        auto* b = color_texture(&encoded);
        auto* c = color_texture(&disposable);
        return a && b && c && a != b && a != c && b != c;
    }

    ~gpu_targets()
    {
        if (linear.ctx) destroy_fbo(&linear);
        if (encoded.ctx) destroy_fbo(&encoded);
        if (disposable.ctx) destroy_fbo(&disposable);
#ifdef TEST_VGUI_SDL3
        if (alternate_pipeline.ctx) destroy_fbo(&alternate_pipeline);
        if (unorm_ctx) vgpu_destroy_context(unorm_ctx);
        if (srgb_ctx) vgpu_destroy_context(srgb_ctx);
        if (device) vgpu_destroy_device(device);
#else
        if (unorm_ctx) free_ovgctx_sdl3(unorm_ctx);
        if (srgb_ctx) free_ovgctx_sdl3(srgb_ctx);
        if (device) free_sdl3gpu_device(device);
#endif
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
    }
};

bool register_fixture(font_cache_cx& cache)
{
    std::ifstream stream(OVG_COLR_FIXTURE_DIR "/OvgColrFixture.ttf", std::ios::binary | std::ios::ate);
    const std::streamoff size = stream.tellg();
    if (size <= 0 || size >= (std::numeric_limits<long>::max)()) return false;
    std::vector<unsigned char> bytes(static_cast<size_t>(size));
    // register_font_memory duplicates the bytes into the HarfBuzz face.
    return stream.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size) &&
        cache.register_font_memory(bytes.data(), static_cast<long>(size), "O2ScopeFixture");
}

enum class route { vector, tile, atlas };

struct frame_case {
    const char* name;
    ovg_ctx_cb* cb;
    font_familys_t* family;
    vg_fbo_t* caller;
    route expected = route::vector;
    bool srgb_bytes = true;
    bool set_clip = false;
    vg_fbo_t* rebind_to = nullptr;
    bool destroy_in_draw = false;
    bool observe = true;
    bool expect_atlas_upload = true;
    bool fail_atlas_upload = false;

    SDL_GPUTexture* original_texture = nullptr;
    backend_ctx* original_ctx = nullptr;
    const void* atlas = nullptr; // Identity only; the fixture cache owns it.
    int draws = 0, inspections = 0;
};

void draw(void* user, rvg_t* canvas)
{
    auto& s = *static_cast<frame_case*>(user);
    ++s.draws;
    if (s.rebind_to) {
        // This caller FBO is a non-owning alias. Both actual FBOs remain owned
        // by gpu_targets; copying into the alias must not free either one.
        *s.caller = *s.rebind_to;
        check(color_texture(s.caller) != s.original_texture, s.name, "caller now names the sRGB attachment");
    }
    if (s.destroy_in_draw) {
        destroy_fbo(s.caller);
        *s.caller = {};
    }
    glm::ivec4 clip{};
    s.cb->get_clip_rect(canvas, &clip);
    check(clip == glm::ivec4{}, s.name, "CPU clip must start empty on the reused canvas");
    if (s.set_clip) {
        clip = clip_rect;
        s.cb->set_clip_rect(canvas, &clip);
        s.cb->get_clip_rect(canvas, &clip);
        check(clip == clip_rect, s.name, "first frame set a nonempty CPU clip");
    }
    text_st_t text{};
    text.pos = {28, 30};
    text.text = s.expected == route::atlas ? "A" : colrv1;
    text.text_len = -1;
    text_style_t style{};
    style.family = s.family;
    style.fontsize = s.expected == route::atlas ? small_px : large_px;
    style.color = body;
    text_box_rt box{};
    box.baseline = static_cast<int>(style.fontsize);
    s.cb->add_text(canvas, &text, &style, &box);
}

bool vector_fill(const ovg_draw_data_t& data, const vgcmd_t& cmd, bool gradient)
{
    if (cmd.stype != DRAW_VG || cmd.type != 0 || !cmd.state ||
        cmd.vertex.x < 0 || cmd.vertex.y < 3 || cmd.index.x < 0 || cmd.index.y < 3 ||
        size_t(cmd.vertex.x) + cmd.vertex.y > data.v_count ||
        size_t(cmd.index.x) + cmd.index.y > data.i_count) return false;
    const auto* pattern = cmd.state->pattern;
    if (!gradient) return !pattern;
    return pattern && pattern->type == VG_PATTERN_TYPE_LINEAR && pattern->data &&
        static_cast<const vg_gradient_t*>(pattern->data)->type == 7; // COLR gradient command ABI
}

void inspect_frame(void* user, const ovg_draw_data_t& data)
{
    auto& s = *static_cast<frame_case*>(user);
    ++s.inspections;
    check(s.draws == 1, s.name, "inspect runs after drawing");
    if (s.original_texture) {
        check(data.fbo && data.fbo != s.caller && data.fbo->ctx == s.original_ctx &&
            color_texture(data.fbo) == s.original_texture,
            s.name, "consume uses a snapshot retaining the original native color attachment");
    } else {
        check(!data.fbo, s.name, "no target reaches consume when entered without a target");
    }
    if (s.expected == route::vector) {
        const size_t offset = s.set_clip ? 1 : 0;
        if (check(data.count == offset + 2 && data.uboCount == 1 && data.image_desc_count == 0 &&
                data.v1_count == 0 && data.ig_count == 0, s.name, "expected only two O2 fills, no bitmap"))
            check(vector_fill(data, data.d[offset].vg, false) && vector_fill(data, data.d[offset + 1].vg, true),
                s.name, "expected nonempty ordered solid and gradient meshes");
        if (s.set_clip && data.count) {
            const auto& cmd = data.d[0].vg;
            check(cmd.stype == DRAW_VG && cmd.type == 2 && cmd.full_screen_quad == -1 &&
                cmd.bounds == glm::vec4(clip_rect), s.name, "caller's clip command precedes the fills");
        }
        return;
    }
    if (!check(data.count == 1 && data.d[0].g.stype == DRAW_GEOM && data.v1_count == 4 &&
            data.ig_count == 6 && data.v_count == 0 && data.i_count == 0 && data.uboCount == 0,
            s.name, "expected exactly one O1 quad and no O2 geometry")) return;
    const bool tile = s.expected == route::tile;
    const auto& cmd = data.d[0].g;
    check(cmd.texture && !cmd.texture_mask && cmd.elemCount == 6 &&
        bool(cmd.state.flags & ovg_color_tile_clip) == tile &&
        data.vertex1[0].color == (tile ? 0xffffffffu : body), s.name, "quad samples the intended O1 kind");
    if (!tile && !s.expect_atlas_upload) {
        check(data.image_desc_count == 0 && cmd.texture && static_cast<vg_image_t*>(cmd.texture)->id,
            s.name, "GPU submission acknowledges the atlas upload; do not upload it again");
        return;
    }
    if (!check(data.image_desc_count == 1, s.name, "expected exactly one registered O1 image")) return;
    const auto& image = *data.image_desc[0];
    check(image.img == cmd.texture && image.width > 0 && image.height > 0 && image.pixels &&
        image.format == VG_FORMAT_BGRA8 && image.stride == image.width * 4 &&
        (image.idx == ovg_color_tile_tag) == tile, s.name, "image registration matches the quad texture");
    if (!tile) {
        check(image.dirty && image.x == 0 && image.y == 0 && image.w == image.width && image.h == image.height,
            s.name, "expected a dirty full atlas upload for the monochrome A");
        s.atlas = cmd.texture;
    }
}

const void* run(rvg_t* canvas, frame_case s)
{
    s.original_texture = color_texture(s.caller);
    s.original_ctx = s.caller ? s.caller->ctx : nullptr;
    ovg_colr_test_options options{};
    options.fail_atlas_upload = s.fail_atlas_upload;
    const ovg_colr_sdl3_observer observer{s.observe ? inspect_frame : nullptr, s.fail_atlas_upload ? &options : nullptr};
    render_scope(canvas, s.caller, s.srgb_bytes, draw, &s, &observer);
    check(s.draws == 1 && s.inspections == (s.observe ? 1 : 0), s.name,
        "production wrapper must draw and observe exactly once (if observing)");
    return s.atlas;
}

} // namespace

int main()
{
    gpu_targets targets;
    if (!targets.create()) {
        std::fprintf(stderr, "FAIL %s real Vulkan UNORM/sRGB attachments: %s\n", backend, SDL_GetError());
        return 1;
    }
    const std::unique_ptr<font_cache_cx, decltype(&free_font_cache)> cache(new_font_cache(), free_font_cache);
    if (!check(cache && register_fixture(*cache), "setup", "register exact TrueType fixture")) return 1;
    const std::unique_ptr<font_familys_t, decltype(&delete_font_family)> family(
        new_font_family(cache.get(), "O2ScopeFixture", nullptr), delete_font_family);
    const std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
    if (!check(family && family->count == 1 && cb, "setup", "create fixture family and callbacks")) return 1;
    const std::unique_ptr<rvg_t, decltype(cb->destroy_rvg)> canvas(cb->new_rvg(cb->ac), cb->destroy_rvg);
    if (!check(!!canvas, "setup", "create dedicated reusable canvas")) return 1;
    canvas->width = width;
    canvas->height = height;

    // Every A uses this canvas, font cache and 64 px size. Neither the
    // observed nor the unobserved no-target consume can mark it uploaded.
    const auto* unbound = run(canvas.get(), {"cold A with no target", cb.get(), family.get(), nullptr, route::atlas});
    run(canvas.get(), {.name = "A discarded without observer", .cb = cb.get(), .family = family.get(),
        .caller = nullptr, .expected = route::atlas, .observe = false});
    const auto* atlas = run(canvas.get(), {"A retry with target", cb.get(), family.get(), &targets.linear, route::atlas});
    const auto* again = run(canvas.get(), {"A after observed retry", cb.get(), family.get(), &targets.linear, route::atlas});
    check(unbound && unbound == atlas && atlas == again,
        "A after observed retry", "both no-target and valid-target frames register the same cached atlas");
    run(canvas.get(), {.name = "submit A with transfer allocation failure", .cb = cb.get(), .family = family.get(),
        .caller = &targets.linear, .expected = route::atlas, .observe = false, .fail_atlas_upload = true});
    const auto* after_upload_failure = run(canvas.get(),
        {"A after failed transfer allocation", cb.get(), family.get(), &targets.linear, route::atlas});
    check(after_upload_failure && after_upload_failure == atlas, "A after failed transfer allocation",
        "a real submission with no copy must still leave the same atlas dirty");
    run(canvas.get(), {.name = "submit A to the bound attachment", .cb = cb.get(), .family = family.get(),
        .caller = &targets.linear, .expected = route::atlas, .observe = false});
    run(canvas.get(), {.name = "A after real submission", .cb = cb.get(), .family = family.get(),
        .caller = &targets.linear, .expected = route::atlas, .expect_atlas_upload = false});

    run(canvas.get(), {.name = "UNORM with clip", .cb = cb.get(), .family = family.get(),
        .caller = &targets.linear, .set_clip = true});
    run(canvas.get(), {"UNORM next frame, no clip", cb.get(), family.get(), &targets.linear});
    run(canvas.get(), {"sRGB attachment", cb.get(), family.get(), &targets.encoded, route::tile});
#ifdef TEST_VGUI_SDL3
    run(canvas.get(), {"UNORM attachment requires alternate pipeline", cb.get(), family.get(),
        &targets.alternate_pipeline, route::tile});
#endif
    run(canvas.get(), {"no attachment", cb.get(), family.get(), nullptr, route::tile});
    run(canvas.get(), {.name = "UNORM without byte-blend contract", .cb = cb.get(), .family = family.get(),
        .caller = &targets.linear, .expected = route::tile,
        .srgb_bytes = false});

    auto mutable_alias = targets.linear;
    run(canvas.get(), {.name = "caller rebind to sRGB during draw", .cb = cb.get(), .family = family.get(), .caller = &mutable_alias,
        .rebind_to = &targets.encoded});
    run(canvas.get(), {.name = "caller destroys FBO during draw", .cb = cb.get(), .family = family.get(), .caller = &targets.disposable,
        .destroy_in_draw = true});

    if (!failures) std::printf("PASS %s production SDL3 COLR scope (no pixel readback)\n", backend);
    return failures ? 1 : 0;
}
