// O3.2: comparable, queue-drained host measurements. No window or swapchain.
#include <glm/glm.hpp>
#include "ovg.h"
#include "ovg_fonts.h"
#include "ovg_atlas_writes.h"
#include <hb.h>
#include "ovg_text_gradient.h"
#include <vgui/backend/vgui_renderer_sdl3.h>
#include "gpu_test_util.h"
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string_view>
#include <vector>
#include "gradient_card_gpu.h"
#include "gradient_card_encode.h"

// Internal OVG blitter, used by the atlas experiment to force a page-edge write.
void rgba_copy2gray_mul(ovg_image_data*, int x, int y, int w, int h, const uint8_t*, int stride, bool flip_y);

namespace {

constexpr int width = 1300, height = 800, columns = 10;
constexpr int font_px = 32;
constexpr char label[] = "AAAAAA";
constexpr int glyphs_per_label = sizeof(label) - 1;
constexpr auto format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
constexpr char font_name[] = "O3BenchmarkFixture";
constexpr char font_path[] = VGUI_TEXT_GRADIENT_BENCH_FONT;

enum class atlas_check { none, snapshot, writes };
struct settings {
    int warmup = 15;
    int samples = 0; // Set by parse() according to the selected mode.
    int labels = 0; // All three sizes.
    bool frames = false;
    bool cards = false;
    atlas_check atlas = atlas_check::none;
};

void usage(FILE* file) {
    std::fputs("vgui_text_gradient_bench [--cards [--atlas-updates|--atlas-writes]] [--warmup 15] [--samples N] [--labels 10|50|200] [--frames]\n"
        "Outputs JSON Lines summaries (and measured per-frame records with --frames)."
        " Use a Release build for a performance baseline.\n"
        "Default samples: 120 frames, or 40 trial pairs with --atlas-updates/--atlas-writes.\n", file);
}

bool parse(int argc, char** argv, settings& out) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "--frames") { out.frames = true; continue; }
        if (flag == "--cards") { out.cards = true; continue; }
        if (flag == "--atlas-updates" || flag == "--atlas-writes") {
            if (out.atlas != atlas_check::none) return false;
            out.atlas = flag == "--atlas-writes" ? atlas_check::writes : atlas_check::snapshot;
            continue;
        }
        if (++i == argc) return false;
        const std::string_view value = argv[i];
        int number = 0;
        auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), number);
        if (ec != std::errc{} || end != value.data() + value.size() || number < 0 || number > 10000)
            return false;
        if (flag == "--warmup") out.warmup = number;
        else if (flag == "--samples" && number > 0) out.samples = number;
        else if (flag == "--labels" && (number == 10 || number == 50 || number == 200)) out.labels = number;
        else return false;
    }
    if (!out.samples) out.samples = out.atlas == atlas_check::none ? 120 : 40;
    return out.atlas == atlas_check::none || out.cards;
}

struct device {
    SDL_GPUDevice* gpu = nullptr;
    vgpu_device_t* renderer_device = nullptr;

    bool open() {
        if (!SDL_Init(SDL_INIT_VIDEO)) return false;
        // The vector shaders use scalar layout. Context creation also builds
        // the effect pipelines (BaseVertex in present, r16f storage in blur).
        VkPhysicalDeviceVulkan12Features vk12{};
        vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        vk12.scalarBlockLayout = VK_TRUE;
        VkPhysicalDeviceVulkan11Features vk11{};
        vk11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        vk11.pNext = &vk12;
        vk11.shaderDrawParameters = VK_TRUE;
        VkPhysicalDeviceFeatures vk10{};
        vk10.shaderStorageImageExtendedFormats = VK_TRUE;
        SDL_GPUVulkanOptions vk{};
        vk.vulkan_api_version = VK_API_VERSION_1_2;
        vk.feature_list = &vk11;
        vk.vulkan_10_physical_device_features = &vk10;
        const SDL_PropertiesID props = SDL_CreateProperties();
        if (!props) return false;
        if (SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "vulkan") &&
            SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true) &&
            SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, false) &&
            SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &vk))
            gpu = SDL_CreateGPUDeviceWithProperties(props);
        SDL_DestroyProperties(props);
        const char* driver = gpu ? SDL_GetGPUDeviceDriver(gpu) : nullptr;
        if (!driver || std::string_view(driver) != "vulkan") return false;
        renderer_device = vgpu_create_device(gpu);
        return renderer_device && SDL_WaitForGPUIdle(gpu);
    }
    ~device() {
        if (gpu) SDL_WaitForGPUIdle(gpu);
        if (renderer_device) vgpu_destroy_device(renderer_device);
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
    }
};

// Recreate the context, target, shape and glyph caches for each cold sample;
// device, fixture bytes, attachment format and dimensions never change.
struct trial {
    const device& host;
    std::unique_ptr<font_cache_cx, decltype(&free_font_cache)> cache{new_font_cache(), free_font_cache};
    std::unique_ptr<font_familys_t, decltype(&delete_font_family)> family{nullptr, delete_font_family};
    ovg_ctx_cb* cb = new_ctx_cb();
    rvg_t* canvas = nullptr;
    vgpu_ctx_t* renderer = nullptr;
    vg_fbo_t target{};

    explicit trial(const device& host) : host(host) {}
    bool open(std::vector<unsigned char>& bytes, int target_w = width, int target_h = height) {
        if (!cb || !cache || !load_font_from_memory(cache.get(), bytes.data(), static_cast<long>(bytes.size()), font_name))
            return false;
        family.reset(new_font_family(cache.get(), font_name, nullptr));
        if (!family || family->count != 1) return false;
        canvas = cb->new_rvg(cb->ac);
        renderer = vgpu_create_context(host.renderer_device, format, SDL_GPU_TEXTUREFORMAT_INVALID, SDL_GPU_SAMPLECOUNT_1);
        if (!canvas || !renderer) return false;
        target = vgpu_create_fbo(renderer, target_w, target_h);
        canvas->width = target_w;
        canvas->height = target_h;
        return vgpu_fbo_color_texture(&target) && vgpu_fbo_color_format(&target) == format &&
            target.samples == SDL_GPU_SAMPLECOUNT_1 && target.width == target_w && target.height == target_h &&
            !target.window && !target.swapchain && !target.color_msaa_tex && !target.depth_tex;
    }
    ~trial() {
        if (renderer) {
            SDL_WaitForGPUIdle(host.gpu);
            if (target.ctx) vgpu_destroy_fbo(&target);
            vgpu_destroy_context(renderer);
        }
        if (canvas) cb->destroy_rvg(canvas);
        if (cb) free_ctx_cb(cb);
    }
    size_t cpu_font_atlas_bytes() const {
        size_t bytes = 0;
        // Shaping may populate a CPU glyph atlas even when O3 uploads none.
        for (const auto* image : cache->image_cache._data)
            if (image && image->data) bytes += size_t(image->stride) * image->height;
        return bytes;
    }
};

struct paint {
    uint32_t solid;
    int lo, hi;
};
paint frame_paint(int number) {
    // Phase zero is identical between fixed and animated runs. Animation
    // changes RGB, not geometry, text, opacity or cache keys.
    const int p = number % 97;
    return {rgba(21+p, 200-p, 43+p), 16+p, 240-p};
}

constexpr int label_x(int index) { return 8 + (index % columns) * 128; }
constexpr int label_y(int index) { return 5 + (index / columns) * 40; }

struct request {
    trial& t;
    int labels;
    bool gradient;
    paint colors;
    bool probe = false;
};

void set_frame_paint(request& req, bool animated, int frame) {
    req.colors = frame_paint(animated ? frame : 0);
}

void encode(void* opaque, rvg_t* canvas) {
    const auto& req = *static_cast<const request*>(opaque);
    const int size = req.probe ? 200 : font_px;
    text_style_t style{};
    style.family = req.t.family.get();
    style.fontsize = static_cast<float>(size);
    style.color = req.colors.solid;
    text_box_rt box{};
    box.baseline = size;
    box.rc.z = req.probe ? 200.f : font_px * .6f * glyphs_per_label;
    const auto gray = [](int byte) { return rgba(byte, byte, byte); };
    const std::array<ovg_text_gradient_stop, 2> stops{{{0, gray(req.colors.lo)}, {1, gray(req.colors.hi)}}};
    const ovg_text_gradient brush{{0,0}, {1,0}, stops};
    for (int i = 0; i < req.labels; ++i) {
        text_st_t text{};
        text.text = req.probe ? "A" : label;
        text.text_len = req.probe ? 1 : glyphs_per_label;
        text.pos = req.probe ? glm::vec2(32, 30) : glm::vec2(label_x(i), label_y(i));
        if (req.gradient) ovg_add_text_gradient(canvas, &text, &style, &box, &brush);
        else req.t.cb->add_text(canvas, &text, &style, &box);
    }
}

using metrics = ovg_text_gradient_frame_metrics;
struct sample {
    metrics host;
    size_t cpu_font_atlas_pixel_bytes{};
};

bool render(request& req, sample& out) {
    // No explicit wait inside either timing. Drain prior GPU work after each
    // submission (including cold and warmup) before measuring another frame.
    if (!vgpu_text_gradient_render_sdl3_measured(req.t.canvas, &req.t.target, true, encode, &req, out.host)) return false;
    if (!SDL_WaitForGPUIdle(req.t.host.gpu)) return false;
    out.cpu_font_atlas_pixel_bytes = req.t.cpu_font_atlas_bytes();
    return true;
}

bool correct_route(const metrics& m, const request& req, bool cold) {
    const size_t glyphs = req.labels * (req.probe ? 1 : glyphs_per_label);
    if (m.shape_misses != (cold ? 1u : 0u) || !m.vertex_payload_bytes || !m.index_payload_bytes) return false;
    if (req.gradient)
        return m.primary_draws == glyphs && m.gradient_draws == glyphs && !m.atlas_draws &&
            m.vertex_uniform_bytes == glyphs * sizeof(push_constants_t) &&
            m.fragment_uniform_bytes == glyphs * sizeof(vg_gradient_t) && !m.geometry_pipeline_creations &&
            !m.raster_batch_capacity_bytes && !m.gpu_atlas_nominal_bytes && !m.atlas_upload_bytes &&
            m.gradient_arena_peak_bytes && m.gradient_mesh_capacity_peak_bytes;
    return m.primary_draws == size_t(req.labels) && m.atlas_draws == m.primary_draws && !m.gradient_draws &&
        m.vertex_uniform_bytes == m.primary_draws * (sizeof(glm::mat4) + sizeof(uint32_t)) &&
        !m.fragment_uniform_bytes && m.geometry_pipeline_creations == (cold ? 1u : 0u) &&
        m.atlas_indices == glyphs * 6 && m.index_payload_bytes == glyphs * 6 * sizeof(uint32_t) &&
        m.vertex_payload_bytes == glyphs * 4 * sizeof(geomVertex1) && m.raster_batch_capacity_bytes &&
        !m.gradient_arena_peak_bytes && !m.gradient_mesh_capacity_peak_bytes && m.gpu_atlas_nominal_bytes &&
        m.atlas_upload_bytes == (cold ? m.gpu_atlas_nominal_bytes : 0);
}

bool readback(trial& t, std::vector<uint32_t>& pixels) {
    const int width = t.canvas->width, height = t.canvas->height;
    auto* device = t.host.gpu;
    const auto release = [device](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(device, p); };
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = width * height * 4;
    const std::unique_ptr<SDL_GPUTransferBuffer, decltype(release)> transfer(SDL_CreateGPUTransferBuffer(device, &info), release);
    if (!transfer) return false;
    auto* cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd) return false;
    auto* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) { SDL_CancelGPUCommandBuffer(cmd); return false; }
    SDL_GPUTextureRegion src{};
    src.texture = vgpu_fbo_color_texture(&t.target);
    src.w = width;
    src.h = height;
    src.d = 1;
    SDL_GPUTextureTransferInfo dst{};
    dst.transfer_buffer = transfer.get();
    SDL_DownloadFromGPUTexture(copy, &src, &dst);
    SDL_EndGPUCopyPass(copy);
    auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) return false;
    const bool complete = SDL_WaitForGPUFences(device, true, &fence, 1);
    SDL_ReleaseGPUFence(device, fence);
    if (!complete) return false;
    pixels.resize(width * height);
    const auto* mapped = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(device, transfer.get(), false));
    if (!mapped) return false;
    for (auto& pixel : pixels) { pixel = rgba(mapped[0], mapped[1], mapped[2], mapped[3]); mapped += 4; }
    SDL_UnmapGPUTransferBuffer(device, transfer.get());
    return true;
}

int channel(uint32_t pixel, int shift) { return int((pixel >> shift) & 255); }

int expected_gray(int lo, int hi, double t) {
    const auto linear = [](int byte) {
        const double s = byte / 255.;
        return s <= .04045 ? s / 12.92 : std::pow((s + .055) / 1.055, 2.4);
    };
    const double c = std::lerp(linear(lo), linear(hi), std::clamp(t, 0., 1.));
    return static_cast<int>(std::lround(255. * (c <= .0031308 ? c * 12.92 : 1.055 * std::pow(c, 1./2.4) - .055)));
}

bool near_pixel(uint32_t pixel, uint32_t expected, int tolerance) {
    for (int shift = 0; shift != 32; shift += 8)
        if (std::abs(channel(pixel, shift) - channel(expected, shift)) > tolerance) return false;
    return true;
}

bool verify_grid(const request& req, const std::vector<uint32_t>& pixels, paint expected, bool report_failure = true) {
    for (int i = 0; i < req.labels; ++i) {
        for (int glyph = 0; glyph < glyphs_per_label; ++glyph) {
            // The fixture A has a crossbar at (500,240) of the 1000-unit em,
            // and a 600-unit advance. Accept +/-1 physical px for atlas snaps.
            const int x0 = label_x(i);
            const int x = x0 + static_cast<int>(font_px * (.5 + .6 * glyph));
            const int y = label_y(i) + static_cast<int>(font_px * .76);
            bool found = false;
            for (int yy = y-1; yy <= y+1 && !found; ++yy) for (int xx = x-1; xx <= x+1; ++xx) {
                const uint32_t pixel = pixels[yy * width + xx];
                if (req.gradient) {
                    const int gray = expected_gray(expected.lo, expected.hi, (xx + .5 - x0) / (font_px * .6 * glyphs_per_label));
                    if (near_pixel(pixel, rgba(gray, gray, gray), 3)) { found = true; break; }
                } else {
                    const int a = channel(pixel, 24);
                    const auto premul = [&](int shift) { return (channel(expected.solid, shift) * a + 127) / 255; };
                    if (a >= 128 && near_pixel(pixel, rgba(premul(0), premul(8), premul(16), a), 3)) { found = true; break; }
                }
            }
            if (!found) {
                if (report_failure)
                    std::fprintf(stderr, "readback: %s label %d glyph %d missing/wrong tint, pixel (%d,%d)=%08x\n",
                        req.gradient ? "gradient" : "solid", i, glyph, x, y, pixels[y * width + x]);
                return false;
            }
        }
    }
    return true;
}

bool verify_animation(request& req, std::vector<uint32_t>& pixels) {
    auto& t = req.t;
    const auto draw = [&](int frame) {
        set_frame_paint(req, true, frame);
        return vgpu_text_gradient_render_sdl3(t.canvas, &t.target, true, encode, &req) && SDL_WaitForGPUIdle(t.host.gpu);
    };
    // Replay consecutive phases on this case's context and target after its
    // last sample. The wrap gives a delta larger than readback tolerance;
    // the oracle is independent of both the schedule helper and req.colors.
    const paint before_wrap{rgba(117, 104, 139), 112, 144};
    const paint after_wrap{rgba(21, 200, 43), 16, 240};
    if (!draw(96) || !readback(t, pixels) || !verify_grid(req, pixels, before_wrap)) return false;
    // Negative control: reusing the first real readback at frame 97 must fail.
    if (verify_grid(req, pixels, after_wrap, false)) {
        std::fputs("animation probe accepts frozen pixels at the schedule wrap\n", stderr);
        return false;
    }
    return draw(97) && readback(t, pixels) && verify_grid(req, pixels, after_wrap);
}

bool verify_fixed_probe(const device& host, std::vector<unsigned char>& font) {
    trial t(host);
    if (!t.open(font)) return false;
    request req{t, 1, true, {rgba(0,255,0), 0, 255}, true};
    sample frame{};
    std::vector<uint32_t> pixels;
    if (!render(req, frame) || !correct_route(frame.host, req, true) || !readback(t, pixels)) return false;
    // Ink at x=132.5 is near t=.5: linear-light black/white must read ~188,
    // not bytewise 128, fallback green, clear or an empty encoded-only frame.
    return near_pixel(pixels[182 * width + 132], rgba(188,188,188), 3) && pixels[144 * width + 132] == 0;
}

struct counter {
    const char* name;
    size_t metrics::*member;
};
constexpr counter counters[]{
    {"shape_misses", &metrics::shape_misses},
    {"text_draw_calls", &metrics::primary_draws},
    {"gradient_draw_calls", &metrics::gradient_draws},
    {"atlas_draw_calls", &metrics::atlas_draws},
    {"vertex_payload_bytes", &metrics::vertex_payload_bytes},
    {"index_payload_bytes", &metrics::index_payload_bytes},
    {"vertex_uniform_bytes", &metrics::vertex_uniform_bytes},
    {"fragment_uniform_bytes", &metrics::fragment_uniform_bytes},
    {"geometry_pipeline_creations", &metrics::geometry_pipeline_creations},
    {"cpu_raster_batch_capacity_bytes", &metrics::raster_batch_capacity_bytes},
    {"cpu_gradient_arena_peak_bytes", &metrics::gradient_arena_peak_bytes},
    {"cpu_gradient_mesh_capacity_peak_bytes", &metrics::gradient_mesh_capacity_peak_bytes},
    {"gpu_atlas_nominal_bytes", &metrics::gpu_atlas_nominal_bytes},
    {"atlas_upload_bytes", &metrics::atlas_upload_bytes},
};

void print_counters(const sample& s) {
    for (const auto& [name, member] : counters) std::printf(",\"%s\":%zu", name, s.host.*member);
    std::printf(",\"cpu_font_atlas_pixel_bytes\":%zu", s.cpu_font_atlas_pixel_bytes);
}

bool same_counters(const sample& a, const sample& b) {
    for (const auto& [name, member] : counters) if (a.host.*member != b.host.*member) return false;
    return a.cpu_font_atlas_pixel_bytes == b.cpu_font_atlas_pixel_bytes;
}

void print_frame(const sample& s) {
    std::printf("\"encode_us\":%.3f,\"submit_host_us\":%.3f", s.host.encode_us, s.host.submit_host_us);
    print_counters(s);
}

void print_distribution(const char* key, std::vector<double>& values) {
    std::sort(values.begin(), values.end());
    const size_t n = values.size();
    const double median = (values[(n-1)/2] + values[n/2]) * .5;
    const double p95 = values[(n * 95 + 99) / 100 - 1]; // Nearest rank.
    std::printf("\"%s\":{\"median\":%.3f,\"p95\":%.3f}", key, median, p95);
}

bool run_case(const device& host, std::vector<unsigned char>& font, const settings& opts,
    int labels, bool gradient, bool animated) {
    trial t(host);
    if (!t.open(font)) return false;
    const char* path = gradient ? "gradient" : "solid";
    const char* motion = animated ? "animated" : "fixed";
    request req{t, labels, gradient, {}};
    sample first{};
    std::vector<sample> hot;
    hot.reserve(opts.samples);
    for (int frame = 0; frame <= opts.warmup + opts.samples; ++frame) {
        set_frame_paint(req, animated, frame);
        sample s{};
        if (!render(req, s) || !correct_route(s.host, req, frame == 0)) {
            std::fprintf(stderr, "%d/%s/%s frame %d invalid: shape=%zu draws=%zu gradient=%zu atlas=%zu atlas_indices=%zu "
                "vertex/index bytes=%zu/%zu vertex/fragment uniform bytes=%zu/%zu geometry pipeline creations=%zu\n",
                labels, path, motion, frame, s.host.shape_misses, s.host.primary_draws, s.host.gradient_draws,
                s.host.atlas_draws, s.host.atlas_indices, s.host.vertex_payload_bytes, s.host.index_payload_bytes,
                s.host.vertex_uniform_bytes, s.host.fragment_uniform_bytes, s.host.geometry_pipeline_creations);
            return false;
        }
        if (frame == 0) first = s;
        else if (frame > opts.warmup) {
            if (!hot.empty() && !same_counters(s, hot.front())) {
                std::fprintf(stderr, "%d/%s/%s frame %d changed hot counters\n", labels, path, motion, frame);
                return false;
            }
            hot.push_back(s);
        }
    }
    std::vector<uint32_t> pixels;
    const paint final_paint = frame_paint(animated ? opts.warmup + opts.samples : 0);
    if (!readback(t, pixels) || !verify_grid(req, pixels, final_paint)) return false;
    if (animated && !verify_animation(req, pixels)) {
        std::fputs("Consecutive animation probe failed at frames 96/97\n", stderr);
        return false;
    }

    if (opts.frames) {
        for (int i = 0; i < opts.samples; ++i) {
            std::printf("{\"kind\":\"hot_frame\",\"labels\":%d,\"path\":\"%s\",\"motion\":\"%s\",\"frame\":%d,",
                labels, path, motion, opts.warmup + i + 1);
            print_frame(hot[i]);
            std::puts("}");
        }
    }
    std::vector<double> encode_times, submit_times;
    for (const auto& s : hot) { encode_times.push_back(s.host.encode_us); submit_times.push_back(s.host.submit_host_us); }
    std::printf("{\"kind\":\"case\",\"labels\":%d,\"path\":\"%s\",\"motion\":\"%s\",\"first\":{", labels, path, motion);
    print_frame(first);
    std::printf("},\"hot\":{");
    print_distribution("encode_us", encode_times);
    std::putchar(',');
    print_distribution("submit_host_us", submit_times);
    print_counters(hot.front()); // Verified identical for every hot sample.
    std::printf("},\"readback_verified_glyphs\":%d}\n", labels * glyphs_per_label);
    return true;
}

void json_string(const char* value) {
    std::putchar('"');
    for (const unsigned char c : std::string_view(value ? value : "")) {
        if (c == '\\' || c == '"') std::printf("\\%c", c);
        else if (c < 32) std::printf("\\u%04x", unsigned(c));
        else std::putchar(c);
    }
    std::putchar('"');
}

void print_metadata(const device& host, const settings& opts) {
    const auto properties = SDL_GetGPUDeviceProperties(host.gpu);
    const auto sdl = SDL_GetVersion();
    std::printf("{\"kind\":\"metadata\",\"schema\":1,\"backend\":\"vgui_sdl3_vulkan\",\"sdl\":\"%d.%d.%d\",\"device\":",
        SDL_VERSIONNUM_MAJOR(sdl), SDL_VERSIONNUM_MINOR(sdl), SDL_VERSIONNUM_MICRO(sdl));
    json_string(SDL_GetStringProperty(properties, SDL_PROP_GPU_DEVICE_NAME_STRING, ""));
    std::printf(",\"driver_version\":");
    json_string(SDL_GetStringProperty(properties, SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING, ""));
    std::printf(",\"font_fixture\":\"OvgColorGlyphFixture.ttf\",\"text\":\"%s\",\"font_px\":%d,"
        "\"width\":%d,\"height\":%d,\"format\":\"RGBA8_UNORM\",\"samples_per_pixel\":1,"
        "\"warmup\":%d,\"hot_samples\":%d,\"labels_filter\":%d,\"per_frame\":%s,"
        "\"gpu_target_nominal_bytes\":%d,\"gpu_shared_white_nominal_bytes\":4,"
        "\"gpu_time_us\":null,\"gpu_time_reason\":\"SDL GPU exposes no supported timestamp query\","
        "\"schedule\":\"idle after each submit, outside timing; final grid readback per case; "
        "untimed animation replay on the case target/context at frames 96/97; separate fixed gradient probe\","
        "\"cold_scope\":\"new renderer, target, canvas and font cache; shared device; eager pipeline and other setup outside timing\","
        "\"encode_scope\":\"OVG scope setup, text encoding and draw-list packing; excludes post-submit cleanup\","
        "\"submit_host_scope\":\"atlas/buffer uploads, SDL render-pass encoding and submission; "
        "cold solid includes lazy geometry pipeline creation; host elapsed, not GPU\","
        "\"bytes_scope\":\"logical vertex/index uploads and main pass uniform pushes, referenced GPU atlas texels and CPU font atlas pixels; "
        "selected CPU scratch capacities, not process memory, SDL staging/pool capacity or driver residency\"}\n",
        label, font_px, width, height, opts.warmup, opts.samples, opts.labels, opts.frames ? "true" : "false", width * height * 4);
}

#include "gradient_card_cases.h"
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") { usage(stdout); return 0; }
    settings opts;
    if (!parse(argc, argv, opts)) { usage(stderr); return 2; }
    const char* path = opts.cards ? VGUI_GRADIENT_CARD_FONT : font_path;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff bytes = file.tellg();
    if (bytes <= 0 || bytes > 1024 * 1024) {
        std::fprintf(stderr, "Cannot open benchmark font: %s\n", path);
        return 1;
    }
    std::vector<unsigned char> font(static_cast<size_t>(bytes));
    if (!file.seekg(0).read(reinterpret_cast<char*>(font.data()), bytes)) return 1;
    device host;
    if (!host.open()) { std::fprintf(stderr, "Vulkan initialization failed: %s\n", SDL_GetError()); return 1; }
    if (opts.cards) return run_gradient_cards(host, font, opts) ? 0 : 1;
    print_metadata(host, opts);
    for (const int labels : {10, 50, 200}) {
        if (opts.labels && opts.labels != labels) continue;
        for (const bool gradient : {false, true}) for (const bool animated : {false, true}) {
            if (!run_case(host, font, opts, labels, gradient, animated)) {
                std::fprintf(stderr, "Benchmark case failed (%d labels, %s/%s): %s\n", labels,
                    gradient ? "gradient" : "solid", animated ? "animated" : "fixed", SDL_GetError());
                return 1;
            }
        }
    }
    if (!verify_fixed_probe(host, font)) {
        std::fprintf(stderr, "Fixed gradient probe failed (expected crossbar ~188 and clear counter): %s\n", SDL_GetError());
        return 1;
    }
    std::puts("{\"kind\":\"complete\",\"fixed_gradient_probe\":\"passed\","
        "\"consecutive_animation_probe\":\"passed\",\"freeze_control\":\"rejected\"}");
    return 0;
}
