// O2.2: inspect finalized CPU commands, never submit a GPU frame.
#include <vgui/backend/vgui_renderer_sdl3.h>
#include "ovg.h"
#include "ovg_colr.h"
#include "ovg_colr_sdl3.h"
#include "ovg_color_glyph.h"
#include "ovg_fonts.h"
#include "vulkan_test_device.h"

#include <hb.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

constexpr int width = 1536, height = 560;
constexpr int large_px = 400, small_px = 64;
constexpr int text_x = 28, text_y = 30;
constexpr char v0[] = "\xf0\x9f\x98\x83", v1[] = "\xf0\x9f\x98\x84";
constexpr uint32_t red = 0xff0000ff, blue = 0xffff0000, body = 0xff29c1e1;
constexpr uint32_t prefix = 0xffb95c30, suffix = 0xff137bc5;
constexpr glm::ivec4 external_clip{35, 47, 270, 333};
const glm::mat3x2 affine{glm::vec2{1.25f, .125f}, glm::vec2{.375f, .75f}, glm::vec2{37, 21}};

using result = ovg_colr_result;
int failures = 0;

bool check(bool pass, const char* name, const char* detail)
{
    if (!pass) {
        std::fprintf(stderr, "FAIL %s: %s\n", name, detail);
        ++failures;
    }
    return pass;
}

struct gpu_targets {
    static constexpr auto unorm = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    static constexpr auto srgb = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    SDL_GPUDevice* gpu = nullptr;
    vgpu_device_t* device = nullptr;
    vgpu_ctx_t* ctx = nullptr;
    vg_fbo_t linear_bytes{}, srgb_attachment{};

    bool create()
    {
        if (!SDL_Init(SDL_INIT_VIDEO)) return false;
        gpu = create_offscreen_vulkan_device(false);
        if (gpu) device = vgpu_create_device(gpu);
        if (device) ctx = vgpu_create_context(device, unorm, SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_SAMPLECOUNT_1);
        if (!ctx) return false;
        linear_bytes = vgpu_create_fbo(ctx, width, height, nullptr, 0, unorm, 1);
        srgb_attachment = vgpu_create_fbo(ctx, width, height, nullptr, 0, srgb, 1);
        return linear_bytes.ctx == ctx && srgb_attachment.ctx == ctx &&
            vgpu_fbo_color_texture(&linear_bytes) && vgpu_fbo_color_texture(&srgb_attachment) &&
            vgpu_fbo_color_texture(&linear_bytes) != vgpu_fbo_color_texture(&srgb_attachment) &&
            vgpu_color_format(ctx) == unorm && vgpu_fbo_color_format(&linear_bytes) == unorm &&
            vgpu_fbo_color_format(&srgb_attachment) == srgb;
    }

    ~gpu_targets()
    {
        if (ctx) vgpu_wait_idle(ctx);
        if (linear_bytes.ctx) vgpu_destroy_fbo(&linear_bytes);
        if (srgb_attachment.ctx) vgpu_destroy_fbo(&srgb_attachment);
        if (ctx) vgpu_destroy_context(ctx);
        if (device) vgpu_destroy_device(device);
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
    }
};

struct fixture {
    std::unique_ptr<font_cache_cx, decltype(&free_font_cache)> cache{new_font_cache(), free_font_cache};
    std::vector<unsigned char> bytes;
    font_familys_t* family = nullptr;

    explicit fixture(const char* file, bool change_blob = false)
    {
        std::ifstream stream(std::string(OVG_COLR_FIXTURE_DIR) + "/" + file, std::ios::binary | std::ios::ate);
        const std::streamoff size = stream.tellg();
        if (size <= 0 || size >= (std::numeric_limits<long>::max)()) return;
        bytes.resize(static_cast<size_t>(size));
        if (!stream.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size)) return;
        // Preserve family, layout, and every paint record, but alter the
        // immutable input blob. A family/signature-only allowlist must fail.
        if (change_blob) bytes.push_back(0x5a);
        if (cache && cache->register_font_memory(bytes.data(), static_cast<long>(bytes.size()), "O2ExactFixture"))
            family = new_font_family(cache.get(), "O2ExactFixture", nullptr);
    }

    ~fixture() { if (family) delete_font_family(family); }

    bool valid() const
    {
        if (!family || family->count != 1) return false;
        auto* font = family->familys[0]->font;
        if (hb_face_get_upem(hb_font_get_face(font)) != 1000) return false;
        for (auto [cp, expected] : {std::pair{0x41u, 1u}, {0x1f603u, 3u}, {0x1f604u, 4u}}) {
            hb_codepoint_t gid = 0;
            if (!hb_font_get_nominal_glyph(font, cp, &gid) || gid != expected) return false;
        }
        return true;
    }

    size_t tile_bytes() const { return cache->color_tile_budget->cpu_bytes.load(); }

    bool above_atlas_limit(hb_codepoint_t gid) const
    {
        auto* font = family->familys[0]->font;
        int x = 0, y = 0;
        hb_font_get_scale(font, &x, &y);
        hb_font_set_scale(font, large_px, large_px);
        hb_glyph_extents_t extents{};
        const bool loaded = hb_font_get_glyph_extents(font, gid, &extents);
        hb_font_set_scale(font, x, y);
        return loaded && (extents.width > cache->max_raster_size || -extents.height > cache->max_raster_size);
    }
};

enum class route { invalid, clip, solid, gradient, ordinary_atlas, color_atlas, tile, missing };

// Snapshots store values only; command/state/texture pointers are borrowed
// until the end of consume. Geometry indices use command-local vertex bases.
struct vertex {
    glm::vec2 xy{}, uv{};
    uint32_t color{};
    bool operator==(const vertex&) const = default;
};

struct command {
    route kind = route::invalid;
    glm::ivec2 verts{}, indices{};
    glm::vec4 bounds{};
    glm::mat4 geometry_matrix{1};
    glm::mat3x2 matrix{1};
    uint32_t color{};
    int type{}, ref{}, full_screen{}, fill_rule{}, op{}, flags{}, blend{};
    float opacity{};
    int extend{};
    uint32_t stop_count{};
    std::array<float, 3> stops{};
    std::array<glm::vec4, 3> colors{};
    bool operator==(const command&) const = default;
};

struct frame {
    std::vector<command> commands;
    std::vector<vertex> vector_vertices, geom_vertices;
    std::vector<uint32_t> vector_indices, geom_indices;
    size_t gradients{}, doubled{}, instances{}, images{}, pipelines{}, tiles{}, owned_tiles{};
    bool operator==(const frame&) const = default;
};

template<class V>
void copy_vertices(std::vector<vertex>& out, const V* verts, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        out.push_back({glm::vec2(verts[i].pos), verts[i].uv, verts[i].color});
}

frame snapshot(const ovg_draw_data_t& data)
{
    frame out;
    copy_vertices(out.vector_vertices, data.vg_vertex, data.v_count);
    copy_vertices(out.geom_vertices, data.vertex1, data.v1_count);
    if (data.i_count) out.vector_indices.assign(data.vg_indices, data.vg_indices + data.i_count);
    if (data.ig_count) out.geom_indices.assign(data.geom_indices, data.geom_indices + data.ig_count);
    out.gradients = data.uboCount;
    out.doubled = data.v2_count;
    out.instances = data.instance_count;
    out.pipelines = data.pipeinfo_count;
    out.images = data.image_desc_count;
    for (size_t i = 0; i < data.image_desc_count; ++i) {
        const auto* desc = data.image_desc[i];
        if (desc->idx != ovg_color_tile_tag) continue;
        ++out.tiles;
        const auto tile = ovg_find_color_tile(desc->img);
        if (tile && desc->pixels == tile->pixels.data() && desc->width && desc->height &&
            desc->format == VG_FORMAT_BGRA8 && desc->stride == desc->width * 4 &&
            tile->pixels.size() == size_t(desc->width) * desc->height)
            ++out.owned_tiles;
    }
    for (size_t i = 0; i < data.count; ++i) {
        const auto& raw = data.d[i];
        command c;
        if (raw.vg.stype == DRAW_VG) {
            c.verts = raw.vg.vertex;
            c.indices = raw.vg.index;
            c.bounds = raw.vg.bounds;
            c.type = raw.vg.type;
            c.ref = raw.vg.ref;
            c.full_screen = raw.vg.full_screen_quad;
            if (c.type == 2 && c.full_screen == -1) c.kind = route::clip;
            if (c.type == 0 && raw.vg.state) {
                const auto& st = *raw.vg.state;
                c.matrix = st.pushConsts.mat;
                c.opacity = st.pushConsts.opacity;
                c.op = static_cast<int>(st.curOperator);
                c.fill_rule = st.curFillRule;
                c.color = st.color;
                if (!st.pattern) c.kind = route::solid;
                else if (st.pattern->type == VG_PATTERN_TYPE_LINEAR && st.pattern->data) {
                    const auto& gradient = *static_cast<const vg_gradient_t*>(st.pattern->data);
                    // Use the command ABI value, not a collector success flag.
                    if (gradient.type == 7) {
                        c.kind = route::gradient;
                        c.extend = gradient.extend;
                        c.stop_count = gradient.count;
                        std::copy_n(gradient.stops, c.stops.size(), c.stops.begin());
                        std::copy_n(gradient.colors, c.colors.size(), c.colors.begin());
                    }
                }
            }
        } else if (raw.g.stype == DRAW_GEOM) {
            const auto& g = raw.g;
            c.verts.x = g.vertexOffset;
            c.indices = {static_cast<int>(g.firstIndex), static_cast<int>(g.elemCount)};
            c.geometry_matrix = g.mat;
            c.flags = g.state.flags;
            c.blend = g.state.blendMode;
            if (g.v_offset == 0 && !g.texture_mask && g.elemCount && g.vertexOffset >= 0 &&
                size_t(g.vertexOffset) < data.v1_count &&
                size_t(g.firstIndex) + g.elemCount <= data.ig_count) {
                c.color = data.vertex1[g.vertexOffset].color;
                if (g.state.flags & ovg_color_tile_clip) {
                    if (g.elemCount == 6 && size_t(g.vertexOffset) + 4 <= data.v1_count &&
                        std::all_of(data.vertex1 + g.vertexOffset, data.vertex1 + g.vertexOffset + 4,
                            [&c](const geomVertex1& v) { return v.color == c.color; })) {
                        for (size_t j = 0; j < data.image_desc_count; ++j) {
                            const auto* desc = data.image_desc[j];
                            if (g.texture == desc->img && desc->idx == ovg_color_tile_tag && c.color == 0xffffffff)
                                c.kind = route::tile;
                        }
                        if (!g.texture && c.color == body) c.kind = route::missing;
                    }
                } else if (g.texture && c.color == body) {
                    c.kind = route::ordinary_atlas;
                } else if (g.texture && g.elemCount == 6 && c.color == 0xffffffff) {
                    c.kind = route::color_atlas;
                }
            }
        }
        out.commands.push_back(c);
    }
    return out;
}

struct paint {
    fixture& font;
    const char* text = v1;
    int size = large_px;
    bool transform = false, pending_path = false, recording = false, drop_font_cache = false;
    uint32_t text_color = body;
    float opacity = 1;
    vg_operator_t op = vg_operator_t::VG_OPERATOR_OVER;
};

struct encoded {
    frame commands;
    bool preserved = false, recording_rejected = false;
    size_t tile_bytes_in_consume = 0;
};

encoded encode(const char* name, paint p, vg_fbo_t* target, bool srgb_bytes,
    const ovg_colr_test_options* options = nullptr, bool legacy = false)
{
    const std::unique_ptr<ovg_ctx_cb, decltype(&free_ctx_cb)> cb(new_ctx_cb(), free_ctx_cb);
    if (!check(!!cb, name, "create OVG callbacks")) return {};
    const std::unique_ptr<rvg_t, decltype(cb->destroy_rvg)> canvas(cb->new_rvg(cb->ac), cb->destroy_rvg);
    if (!check(!!canvas, name, "create dedicated canvas")) return {};
    canvas->width = width;
    canvas->height = height;

    struct state {
        ovg_ctx_cb* cb;
        paint p;
        encoded output;
        vg_fbo_t* target;
        const char* name;
        int draws = 0, consumes = 0;
    } state{cb.get(), p, {}, target, name};
    const auto draw = [](void* user, rvg_t* vg) {
        auto& s = *static_cast<struct state*>(user);
        ++s.draws;
        auto& cb = *s.cb;
        cb.set_opacity(vg, s.p.opacity);
        cb.set_operator(vg, static_cast<int>(s.p.op));
        if (s.p.transform) {
            auto clip = external_clip;
            cb.set_clip_rect(vg, &clip);
            cb.set_matrix(vg, &affine);
            cb.set_fill_rule(vg, VG_FILL_RULE_EVEN_ODD);
        }
        glm::vec2 endpoint{};
        size_t segments = 0;
        if (s.p.pending_path) {
            cb.set_source_color(vg, prefix);
            cb.rectangle(vg, 4, 4, 18, 11);
            cb.fill(vg);
            cb.set_source_color(vg, suffix);
            cb.move_to(vg, 11, 501);
            cb.line_to(vg, 41, 504);
            cb.quadratic_to(vg, 53, 506, 36, 521);
            // Do not query path_extents (which finalizes the in-flight contour).
            cb.get_current_point(vg, &endpoint.x, &endpoint.y);
            segments = cb.get_segment_count(vg);
        }
        text_st_t text{};
        text.pos = {text_x, text_y};
        text.text = s.p.text;
        text.text_len = -1;
        text_style_t style{};
        style.family = s.p.font.family;
        style.fontsize = static_cast<float>(s.p.size);
        style.color = s.p.text_color;
        text_box_rt box{};
        box.baseline = s.p.size;
        if (s.p.recording) cb.start_recording(vg);
        cb.add_text(vg, &text, &style, &box);
        if (s.p.recording) {
            auto* rec = cb.stop_recording(vg, nullptr);
            s.output.recording_rejected = !rec;
            if (rec) cb.recording_destroy(rec);
        }
        if (s.p.pending_path) {
            glm::vec2 after{};
            cb.get_current_point(vg, &after.x, &after.y);
            s.output.preserved = segments > 0 && cb.get_segment_count(vg) == segments &&
                endpoint == after && vg->st->color == suffix;
            cb.line_to(vg, 14, 519);
            cb.close_path(vg);
            cb.fill(vg);
        }
        if (s.p.drop_font_cache) s.p.font.cache->clear_load();
    };
    const auto consume = [](void* user, ovg_draw_data_t& data) {
        auto& s = *static_cast<struct state*>(user);
        ++s.consumes;
        check(data.fbo == s.target, s.name, "consume received the intended target");
        s.output.commands = snapshot(data);
        s.output.tile_bytes_in_consume = s.p.font.tile_bytes();
        return false; // Snapshot only: no backend acknowledged an upload.
    };
    if (legacy) {
        draw(&state, canvas.get());
        auto data = get_draw_list(canvas.get());
        consume(&state, data);
    } else {
        ovg_colr_encode_frame(canvas.get(), target, vgpu_colr_target_eligible(target, srgb_bytes),
            draw, consume, &state, options);
    }
    check(state.draws == 1 && state.consumes == 1, name, "draw and consume each run once");
    return std::move(state.output);
}

bool expect_routes(const frame& f, const char* name, std::initializer_list<route> routes)
{
    return check(f.commands.size() == routes.size() &&
        std::equal(routes.begin(), routes.end(), f.commands.begin(),
            [](route expected, const command& c) { return c.kind == expected; }),
        name, "unexpected ordered final commands");
}

bool only_tile(const frame& f, const char* name)
{
    return expect_routes(f, name, {route::tile}) &&
        check(f.tiles == 1 && f.owned_tiles == 1 && f.images == 1 &&
            f.vector_vertices.empty() && f.vector_indices.empty() &&
            f.geom_vertices.size() == 4 && f.geom_indices.size() == 6 &&
            f.gradients == 0, name, "expected one owned O1 tile, no residual O2 geometry/resources");
}

struct probe {
    result actual = result::none;
    unsigned layers = 0;
    ovg_colr_test_options options{};

    probe()
    {
        options.result = &actual;
        options.collected_layers = &layers;
    }

    void expect(const char* name, result wanted, unsigned count) const
    {
        if (actual != wanted || layers != count) {
            std::fprintf(stderr, "FAIL %s: collector result/layers %d/%u, expected %d/%u\n",
                name, static_cast<int>(actual), layers, static_cast<int>(wanted), count);
            ++failures;
        }
    }
};

bool valid_mesh(const frame& f, const command& c)
{
    if (c.verts.x < 0 || c.verts.y < 3 || c.indices.x < 0 || c.indices.y < 3 || c.indices.y % 3 ||
        size_t(c.verts.x) + c.verts.y > f.vector_vertices.size() ||
        size_t(c.indices.x) + c.indices.y > f.vector_indices.size()) return false;
    const auto begin = f.vector_indices.begin() + c.indices.x;
    return std::all_of(begin, begin + c.indices.y, [&c](uint32_t ix) { return ix < uint32_t(c.verts.y); });
}

glm::vec2 device_pos(const command& c, const vertex& v)
{
    return c.matrix * glm::vec3(v.xy, 1);
}

bool solid_mesh(const frame& f, const command& c, uint32_t color)
{
    if (!valid_mesh(f, c)) return false;
    const auto begin = f.vector_vertices.begin() + c.verts.x;
    return std::all_of(begin, begin + c.verts.y, [color](const vertex& v) { return v.color == color; });
}

float cross(glm::vec2 a, glm::vec2 b) { return a.x * b.y - a.y * b.x; }
bool near(float a, float b, float tolerance = 0.001f) { return std::abs(a - b) < tolerance; }

// Interpolate the actual triangles/vertex UVs in the same coordinate space
// that the shader consumes; no rasterization, antialiasing or readback.
bool find_ink(const frame& f, const command& c, glm::vec2 at, float* t = nullptr)
{
    if (!valid_mesh(f, c)) return false;
    const auto* v = f.vector_vertices.data() + c.verts.x;
    const auto* indices = f.vector_indices.data() + c.indices.x;
    for (int i = 0; i < c.indices.y; i += 3) {
        const auto &a = v[indices[i]], &b = v[indices[i + 1]], &d = v[indices[i + 2]];
        const auto p = device_pos(c, a);
        const auto u = device_pos(c, b) - p, w = device_pos(c, d) - p;
        const float area = cross(u, w);
        if (std::abs(area) < 1e-6f) continue;
        const float beta = cross(at - p, w) / area, gamma = cross(u, at - p) / area;
        const float alpha = 1 - beta - gamma;
        if (alpha < -1e-5f || beta < -1e-5f || gamma < -1e-5f) continue;
        if (t) *t = alpha * a.uv.x + beta * b.uv.x + gamma * d.uv.x;
        return true;
    }
    return false;
}

void check_gradient(const frame& frame)
{
    constexpr auto name = "v1 transformed gradient / caller clip";
    if (!expect_routes(frame, name, {route::clip, route::solid, route::gradient})) return;
    const auto& c = frame.commands[2];
    check(frame.commands[0].bounds == glm::vec4(external_clip) && frame.commands[0].verts.y == 0 &&
        frame.commands[0].indices.y == 0, name, "only the caller's rectangular scissor is emitted");
    check(solid_mesh(frame, frame.commands[1], red) && valid_mesh(frame, c) &&
        c.op == static_cast<int>(vg_operator_t::VG_OPERATOR_OVER) && c.opacity == 1.0f &&
        frame.gradients == 1 && frame.images == 0 && frame.geom_vertices.empty(), name,
        "real red/gradient meshes, no glyph clip or texture");
    // Independent CPAL sRGB decode for bytes (128, 64, 192), not a call
    // to the production converter or the original encoded channel values.
    const auto& mid = c.colors[1];
    const auto& end = c.colors[2];
    const float alpha = 128.0f / 255.0f;
    check(c.stop_count == 3 && c.extend == 0 && c.stops == std::array{0.0f, 0.5f, 1.0f} &&
        c.colors[0] == glm::vec4(0, 0, 0, 1) &&
        near(mid.r, 0.2158605f) && near(mid.g, 0.05126946f) && near(mid.b, 0.5271151f) && mid.a == 1 &&
        near(end.r, alpha) && near(end.g, alpha) && near(end.b, alpha) && near(end.a, alpha),
        name, "PAD, sRGB-decoded CPAL mid-stop, and premultiplied translucent white endpoint");
    // From the fixture tables, not the collector: +44/+66 nested translations
    // in TrueType coordinates, Y flipped once, then the caller's sheared CTM.
    const auto at = [](float x, float y) {
        return affine * glm::vec3(text_x + .4f * (x + 44), text_y + large_px - .4f * (y + 66), 1);
    };
    check(find_ink(frame, c, at(370, 330)) && !find_ink(frame, c, at(350, 330)) &&
        !find_ink(frame, c, at(500, 340)), name, "quadratic bulge and empty opposite-winding hole");
    check(find_ink(frame, c, at(600, 420)), name,
        "same-direction overlap remains ink under non-zero, despite caller's even-odd fill rule");
    for (auto [x, y, expected] : {std::array{420.0f, 420.0f, 0.0f},
            std::array{550.0f, 250.0f, 0.5f}, std::array{620.0f, 340.0f, 280.0f / 600.0f}}) {
        float t = 0;
        check(find_ink(frame, c, at(x, y), &t) && near(t, expected), name,
            "triangle UV matches the independent three-point gradient (x-y)/600");
    }
}

void check_cold_callback_creation(const char* primary, vg_fbo_t* target)
{
    // This must be the first COLR encode on this thread: callback tables are TLS.
    constexpr auto first = "cold COLR callback table creation fails";
    fixture cold(primary);
    if (!check(cold.valid(), first, "load a fresh approved font")) return;
    probe fault;
    fault.options.fail_callback_creation = true;
    const auto fallback = encode(first, {cold}, target, true, &fault.options);
    fault.expect(first, result::reservation, 0);
    only_tile(fallback.commands, first);

    constexpr auto retry = "same glyph after callback table creation failure";
    probe recovered;
    const auto success = encode(retry, {cold}, target, true, &recovered.options);
    recovered.expect(retry, result::published, 2);
    const auto& f = success.commands;
    if (expect_routes(f, retry, {route::solid, route::gradient}))
        check(solid_mesh(f, f.commands[0], red) && valid_mesh(f, f.commands[1]) && f.gradients == 1 &&
            f.images == 0 && f.geom_vertices.empty(), retry, "retry publishes only the two vector layers");
}

void check_targets(fixture& positive, gpu_targets& targets)
{
    auto* approved = &targets.linear_bytes;
    auto* srgb = &targets.srgb_attachment;
    constexpr auto name = "attachment before command encoding";
    check(vgpu_colr_target_eligible(approved, true) && !vgpu_colr_target_eligible(srgb, true) &&
        !vgpu_colr_target_eligible(nullptr, true) && !vgpu_colr_target_eligible(approved, false),
        name, "actual UNORM attachment and explicit byte blend required");

    // These two glyphs are cold, and beyond the atlas limit at this size.
    check(positive.tile_bytes() == 0 && positive.above_atlas_limit(3) && positive.above_atlas_limit(4),
        name, "start with two cold glyphs beyond the atlas limit");
    const auto two_solids = encode("v0 built-in authorization", {positive, v0}, approved, true);
    if (expect_routes(two_solids.commands, "v0", {route::solid, route::solid})) {
        const auto& f = two_solids.commands;
        check(solid_mesh(f, f.commands[0], red) && solid_mesh(f, f.commands[1], blue) &&
            f.gradients == 0 && f.images == 0 && f.geom_vertices.empty(), "v0",
            "ordered red/blue vector fills, no texture");
    }
    const auto oblique = encode(name, {.font = positive, .transform = true}, approved, true);
    check_gradient(oblique.commands);
    check(two_solids.tile_bytes_in_consume == 0 && oblique.tile_bytes_in_consume == 0 &&
        positive.tile_bytes() == 0, name, "cold large v0/v1 never allocate O1 tile pixels");

    const auto baseline = encode("default (no opt-in)", {positive}, nullptr, false, nullptr, true);
    only_tile(baseline.commands, "default (no opt-in)");
    for (auto [label, target, declared_bytes] : {
            std::tuple{"sRGB attachment / UNORM context", srgb, true},
            std::tuple{"unbound attachment", static_cast<vg_fbo_t*>(nullptr), true},
            std::tuple{"UNORM without byte-blend declaration", approved, false}}) {
        probe disabled;
        const auto actual = encode(label, {positive}, target, declared_bytes, &disabled.options);
        only_tile(actual.commands, label);
        check(actual.commands == baseline.commands, label, "consume sees the same frame as default O1");
        disabled.expect(label, result::none, 0);
    }
    for (auto [label, scene] : {
            std::pair{"translucent text disabled", paint{.font = positive, .text_color = body & 0x7fffffff}},
            std::pair{"caller opacity disabled", paint{.font = positive, .opacity = .5f}},
            std::pair{"non-OVER operator disabled", paint{.font = positive, .op = vg_operator_t::VG_OPERATOR_SOURCE}}}) {
        probe disabled;
        const auto actual = encode(label, scene, approved, true, &disabled.options);
        only_tile(actual.commands, label);
        disabled.expect(label, result::none, 0);
    }
}

void check_rejections(const char* primary, vg_fbo_t* target)
{
    // Keeping a valid first layer in every negative is what makes early
    // publication observable, even when the completed glyph falls back.
    const struct negative {
        const char* file;
        result expected;
        unsigned collected;
    } negatives[] = {{"stops33.ttf", result::stops, 1}, {"composite.ttf", result::unsupported, 1},
        {"collinear.ttf", result::gradient, 1}, {"near-collinear.ttf", result::gradient, 1},
        {"outside-clip.ttf", result::clip, 1}, {"wide.ttf", result::signature, 971}};
    for (const auto& test : negatives) {
        fixture font(test.file);
        if (!check(font.valid(), test.file, "load exact registered TrueType face and GIDs")) continue;
        if (test.expected == result::stops) {
            // Same real negative, before adding its private test authorization.
            probe unavailable;
            const auto unapproved = encode("unapproved face", {font}, target, true, &unavailable.options);
            only_tile(unapproved.commands, "unapproved face");
            unavailable.expect("unapproved face", result::none, 0);
        }
        probe rejected;
        rejected.options.exact_font = font.bytes;
        rejected.options.gid = 4;
        if (test.expected == result::signature) {
            // Offline graph: 2561 fills. HB 14.3.1: one rectangle plus 970
            // accents. At <=6 path events per contour (one + three each),
            // the truncated walk fits in 17466 path events.
            // Removing signature comparison must fail even if mesh work fails.
            rejected.options.expect_wide = true;
            rejected.options.fill_limit = 3000;
            rejected.options.path_limit = 20000;
        }
        const auto actual = encode(test.file, {font}, target, true, &rejected.options);
        rejected.expect(test.file, test.expected, test.collected);
        only_tile(actual.commands, test.file);
    }

    fixture twin(primary, true);
    if (!check(twin.valid(), "same-name different bytes", "altered blob retains the fixture cmap")) return;
    probe wrong_gid;
    wrong_gid.options.exact_font = twin.bytes;
    wrong_gid.options.gid = 3; // The shaped glyph is 4.
    const auto actual = encode("same-name different bytes", {twin}, target, true, &wrong_gid.options);
    wrong_gid.expect("same-name different bytes", result::none, 0);
    only_tile(actual.commands, "same-name different bytes");
    probe reauthorized;
    reauthorized.options.exact_font = twin.bytes;
    reauthorized.options.gid = 4;
    const auto allowed = encode("same blob, exact shaped GID approved", {twin}, target, true, &reauthorized.options);
    reauthorized.expect("same blob, exact shaped GID approved", result::published, 2);
    expect_routes(allowed.commands, "same blob, exact shaped GID approved", {route::solid, route::gradient});
}

void check_rollback(fixture& positive, vg_fbo_t* target)
{
    const paint scene{.font = positive, .transform = true, .pending_path = true};
    const auto baseline = encode("pure O1 with open caller path", scene, target, false);
    if (expect_routes(baseline.commands, "pure O1 with open caller path",
            {route::clip, route::solid, route::tile, route::solid})) {
        const auto& f = baseline.commands;
        check(baseline.preserved && solid_mesh(f, f.commands[1], prefix) &&
            solid_mesh(f, f.commands[3], suffix) && f.tiles == 1 && f.owned_tiles == 1,
            "pure O1 with open caller path", "both caller fills and a real tile are present");
    }
    for (auto [label, tessellation] : {std::pair{"second-layer tessellation fails", true},
            std::pair{"final frame reservation fails", false}}) {
        probe fault;
        fault.options.fail_tess_layer = tessellation ? 2 : 0;
        fault.options.fail_reservation = !tessellation;
        const auto actual = encode(label, scene, target, true, &fault.options);
        fault.expect(label, tessellation ? result::tessellation : result::reservation, 2);
        check(actual.preserved && actual.commands == baseline.commands, label,
            "same path, ordered draws, geometry, indices, counters and resources as pure O1");
    }
    probe retry;
    const auto recovered = encode("retry after temporary failures", scene, target, true, &retry.options);
    retry.expect("retry after temporary failures", result::published, 2);
    if (expect_routes(recovered.commands, "retry after temporary failures",
            {route::clip, route::solid, route::solid, route::gradient, route::solid})) {
        const auto& f = recovered.commands;
        check(recovered.preserved && f.images == 0 && f.gradients == 1 &&
            solid_mesh(f, f.commands[1], prefix) && solid_mesh(f, f.commands[4], suffix),
            "retry after temporary failures", "success also preserves the unfinished caller path");
    }
}

void check_order_and_routes(fixture& positive, vg_fbo_t* target)
{
    probe exactly;
    exactly.options.fill_limit = 2;
    const auto accepted = encode("N layers accepted", {positive}, target, true, &exactly.options);
    exactly.expect("N layers accepted", result::published, 2);
    expect_routes(accepted.commands, "N layers accepted", {route::solid, route::gradient});

    probe over;
    over.options.fill_limit = 1;
    const auto rejected = encode("N+1 layers rejected", {positive}, target, true, &over.options);
    over.expect("N+1 layers rejected", result::limit, 1);
    const bool valid_o1_control = only_tile(rejected.commands, "N+1 layers rejected");

    probe recording;
    const auto rec = encode("recorded glyph", {.font = positive, .recording = true}, target, true, &recording.options);
    recording.expect("recorded glyph", result::none, 0);
    only_tile(rec.commands, "recorded glyph");
    check(rec.recording_rejected, "recorded glyph", "never cache the O1 tile command for target-agnostic replay");

    constexpr auto small_recording = "recorded 64px COLR atlas glyph";
    const paint small_scene{.font = positive, .size = small_px, .recording = true};
    probe small_probe;
    const auto small_rec = encode(small_recording, small_scene, target, true, &small_probe.options);
    small_probe.expect(small_recording, result::none, 0);
    const auto& small_frame = small_rec.commands;
    if (expect_routes(small_frame, small_recording, {route::color_atlas}))
        check(small_frame.tiles == 0 && small_frame.gradients == 0 && small_frame.images == 1 &&
            small_frame.vector_vertices.empty() && small_frame.geom_vertices.size() == 4 &&
            small_frame.geom_indices.size() == 6, small_recording, "live frame still draws one O1 color atlas quad");
    check(small_rec.recording_rejected, small_recording, "never record the frame-owned O1 atlas quad for replay");

    const auto small_o1 = encode("recorded 64px glyph default O1", small_scene, nullptr, false, nullptr, true);
    check(!small_o1.recording_rejected && small_o1.commands == small_frame, small_recording,
        "snapshot leaves the atlas upload pending and recording rejection is confined to the private scope");

    probe ordinary;
    const auto normal = encode("ordinary A", {positive, "A"}, target, true, &ordinary.options);
    const auto normal_o1 = encode("ordinary A default", {positive, "A"}, nullptr, false, nullptr, true);
    ordinary.expect("ordinary A", result::none, 0);
    if (expect_routes(normal.commands, "ordinary A", {route::solid})) {
        check(solid_mesh(normal.commands, normal.commands.commands[0], body) &&
            normal.commands.images == 0 && normal.commands == normal_o1.commands,
            "ordinary A", "normal monochrome outline is unchanged");
    }

    constexpr auto small = "A" "\xf0\x9f\x98\x84" "A";
    const auto small_run = encode("atlas / O2 / atlas in one run", {positive, small, small_px}, target, true);
    // No O1 fallback in this run. O2 must itself prevent atlas batching
    // from moving the second A (which shares the first A's atlas).
    if (expect_routes(small_run.commands, "atlas / O2 / atlas in one run",
            {route::ordinary_atlas, route::solid, route::gradient, route::ordinary_atlas})) {
        const auto& f = small_run.commands;
        check(f.tiles == 0 && f.geom_vertices.size() == 8 && f.geom_indices.size() == 12 &&
            f.gradients == 1 && valid_mesh(f, f.commands[2]),
            "atlas / O2 / atlas in one run", "two A quads and no submitted COLR bitmap");
    }

    constexpr auto mixed = "A" "\xf0\x9f\x98\x83" "\xf0\x9f\x98\x84" "A";
    probe mixed_budget;
    // v0 has two rectangles (at most 12 callbacks); v1 has a
    // rectangle plus three contours, exceeding 12 after its legal first layer.
    mixed_budget.options.path_limit = 12;
    const auto ordered = encode("outline / O2 / O1 / outline in one run", {positive, mixed}, target, true,
        &mixed_budget.options);
    mixed_budget.expect("outline / O2 / O1 / outline in one run", result::limit, 1);
    if (expect_routes(ordered.commands, "outline / O2 / O1 / outline in one run",
            {route::solid, route::solid, route::solid, route::tile, route::solid})) {
        const auto& f = ordered.commands;
        const auto em_at = [](float advances, float x, float y) {
            return glm::vec2(text_x + large_px * (advances + x / 1000),
                text_y + large_px * (1 - y / 1000));
        };
        check(valid_o1_control && solid_mesh(f, f.commands[0], body) && solid_mesh(f, f.commands[1], red) &&
            solid_mesh(f, f.commands[2], blue) && solid_mesh(f, f.commands[4], body) &&
            f.tiles == 1 && f.owned_tiles == 1 && f.gradients == 0 &&
            find_ink(f, f.commands[0], em_at(0, 180, 100)) &&
            find_ink(f, f.commands[2], em_at(.6f, 500, 350)) &&
            find_ink(f, f.commands[4], em_at(2.6f, 180, 100)) &&
            near(f.geom_vertices[f.commands[3].verts.x].xy.x - rejected.commands.geom_vertices.front().xy.x,
                1.6f * large_px), "outline / O2 / O1 / outline in one run",
            "glyphs retain the fixture's advances and command order across route changes");
    }
}

void check_ownership(const char* primary, vg_fbo_t* target)
{
    fixture vector_font(primary), tile_font(primary);
    if (!check(vector_font.valid() && tile_font.valid(), "frame resource ownership", "load fresh fonts")) return;
    const auto vector = encode("frame owns vector paint after cache clear",
        {.font = vector_font, .transform = true, .drop_font_cache = true}, target, true);
    check_gradient(vector.commands);
    const auto tile = encode("frame owns tile pixels after cache clear",
        {.font = tile_font, .drop_font_cache = true}, target, false);
    only_tile(tile.commands, "frame owns tile pixels after cache clear");
    check(tile.tile_bytes_in_consume > 0 && tile_font.tile_bytes() == 0,
        "frame owns tile pixels after cache clear", "tile lives through consume and drops when the frame clears");
}

} // namespace

int main()
{
    const char* primary = "OvgColrFixture.ttf";
    fixture positive(primary);
    if (!check(positive.valid(), primary, "load exact registered TrueType face and GIDs")) return 1;
    gpu_targets targets;
    if (!targets.create()) {
        std::fprintf(stderr, "FAIL real Vulkan VGUI UNORM/sRGB attachments: %s\n", SDL_GetError());
        return 1;
    }
    check_cold_callback_creation(primary, &targets.linear_bytes);
    check_targets(positive, targets);
    check_rejections(primary, &targets.linear_bytes);
    check_rollback(positive, &targets.linear_bytes);
    check_order_and_routes(positive, &targets.linear_bytes);
    check_ownership(primary, &targets.linear_bytes);
    if (!failures) std::puts("PASS O2.2 command-level COLR vector transaction and O1 fallback");
    return failures ? 1 : 0;
}
