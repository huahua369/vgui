// O3.3.3: same production renderer within each pair; only the upload policy differs.
#include <glm/glm.hpp>
#include "gradient_card_workload.h"
#include "ovg_fonts.h"
#include "vulkan_test_device.h"
#include <hb.h>
#ifdef TEST_VGUI_SDL3
#include <vgui/vgui.h>
#include <vgui/backend/vgui_renderer_sdl3.h>
#else
#include "ovg_renderer_sdl3.h"
#endif

#include <charconv>
#include <chrono>
#include <fstream>
#include <iterator>
#include <memory>
#include <string_view>

namespace {
using namespace card_workload;
using clock_type = std::chrono::steady_clock;
constexpr auto format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
constexpr auto samples = SDL_GPU_SAMPLECOUNT_1;
constexpr char font_name[] = "Atlas Bench DejaVu";
#ifdef TEST_VGUI_SDL3
constexpr char backend[] = "vgui";
using device_t = vgpu_device_t;
using renderer_t = vgpu_ctx_t;
constexpr auto make_device = [](SDL_GPUDevice* gpu) { return vgpu_create_device(gpu); };
constexpr auto free_device = vgpu_destroy_device;
constexpr auto make_renderer = vgpu_create_context;
constexpr auto free_renderer = vgpu_destroy_context;
constexpr auto free_target = vgpu_destroy_fbo;
constexpr auto color_texture = vgpu_fbo_color_texture;
constexpr auto render = vgpu_text_gradient_render_sdl3;
#else
constexpr char backend[] = "ovg";
using device_t = ovg_device_t;
using renderer_t = ovg_ctx_t;
constexpr auto make_device = new_sdl3gpu_device;
constexpr auto free_device = free_sdl3gpu_device;
constexpr auto make_renderer = new_ovgctx_sdl3;
constexpr auto free_renderer = free_ovgctx_sdl3;
constexpr auto free_target = free_vgfbo_sdl3;
constexpr auto color_texture = ovg_fbo_color_texture;
constexpr auto render = ovg_text_gradient_render_sdl3;
#endif

struct settings {
    int warmup = 15, pairs = 40, labels = 0;
    bool frames = false;
};
void usage(FILE* file) {
    std::fprintf(file,"%s_gradient_card_atlas_bench [--warmup 15] [--samples 40] [--labels 10|50|200] [--frames]\n"
        "Windowless Vulkan; --samples counts independent pairs per size. Reports JSON Lines.\n",backend);
}
bool parse(int argc, char** argv, settings& out) {
    for (int i=1; i<argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag=="--frames") { out.frames = true; continue; }
        if (++i==argc) return false;
        const std::string_view arg = argv[i];
        int value{};
        const auto [end,ec] = std::from_chars(arg.data(),arg.data()+arg.size(),value);
        if (ec!=std::errc{} || end!=arg.data()+arg.size() || value<0 || value>10000) return false;
        if (flag=="--warmup") out.warmup = value;
        else if (flag=="--samples" && value>0) out.pairs = value;
        else if (flag=="--labels" && (value==10 || value==50 || value==200)) out.labels = value;
        else return false;
    }
    return true;
}

struct device {
    SDL_GPUDevice* gpu{};
    device_t* backend_device{};
    SDL_GPUTextureFormat depth = SDL_GPU_TEXTUREFORMAT_INVALID;
    bool open() {
        if (!SDL_Init(SDL_INIT_VIDEO)) return false;
        gpu = create_offscreen_vulkan_device(false);
        const char* driver = gpu ? SDL_GetGPUDeviceDriver(gpu) : nullptr;
        if (!gpu) return false;
        if (!driver || std::string_view(driver)!="vulkan") return SDL_SetError("A Vulkan device is required");
#ifndef TEST_VGUI_SDL3
        const auto supports_depth = [&](SDL_GPUTextureFormat f) {
            return SDL_GPUTextureSupportsFormat(gpu,f,SDL_GPU_TEXTURETYPE_2D,SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        };
        depth = supports_depth(SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT) ?
            SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT : SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
        if (!supports_depth(depth)) return SDL_SetError("OVG requires a depth/stencil attachment");
#endif
        backend_device = make_device(gpu);
        return backend_device && SDL_WaitForGPUIdle(gpu);
    }
    ~device() {
        if (gpu) SDL_WaitForGPUIdle(gpu);
        if (backend_device) free_device(backend_device);
        if (gpu) SDL_DestroyGPUDevice(gpu);
        SDL_Quit();
    }
};

struct trial {
    const device& host;
    std::unique_ptr<font_cache_cx,decltype(&free_font_cache)> cache{new_font_cache(),free_font_cache};
    std::unique_ptr<font_familys_t,decltype(&delete_font_family)> family{nullptr,delete_font_family};
    ovg_ctx_cb* cb = new_ctx_cb();
    rvg_t* canvas{};
    renderer_t* renderer{};
    vg_fbo_t target{};

    bool open(std::vector<unsigned char>& bytes) {
        if (!cb || !cache) return SDL_SetError("Could not create the card trial caches");
        if (!load_font_from_memory(cache.get(),bytes.data(),static_cast<long>(bytes.size()),font_name))
            return SDL_SetError("Could not load bundled DejaVuSans.ttf");
        family.reset(new_font_family(cache.get(),font_name,nullptr));
        if (!family || family->count!=1) return SDL_SetError("Expected exactly one card font face");
        canvas = cb->new_rvg(cb->ac);
        if (!canvas) return SDL_SetError("Could not create the card canvas");
        canvas->width = target_w;
        canvas->height = target_h;
        renderer = make_renderer(host.backend_device,format,host.depth,samples);
        if (!renderer) return false;
#ifdef TEST_VGUI_SDL3
        target = vgpu_create_fbo(renderer,target_w,target_h);
        target.clear = true;
        if (target.samples!=samples || target.color_msaa_tex || target.depth_tex ||
            vgpu_fbo_color_format(&target)!=format) return SDL_SetError("Expected single-sample VGUI RGBA8 FBO without depth");
#else
        target = new_vgfbo_sdl3(renderer,target_w,target_h);
        if (!target.depthStencilTex || target.colorTexMS) return SDL_SetError("Expected single-sample OVG FBO with stencil");
#endif
        if (!color_texture(&target) || target.window || target.swapchain ||
            target.width!=target_w || target.height!=target_h) return SDL_SetError("Missing or invalid offscreen card texture");
        return SDL_WaitForGPUIdle(host.gpu);
    }
    ~trial() {
        if (renderer) {
            SDL_WaitForGPUIdle(host.gpu);
            if (target.ctx) free_target(&target);
            free_renderer(renderer);
        }
        if (canvas) cb->destroy_rvg(canvas);
        if (cb) free_ctx_cb(cb);
    }
};

using pixels = std::vector<uint32_t>;
bool readback(trial& t, pixels& out) {
    auto* gpu = t.host.gpu;
    const auto release = [gpu](SDL_GPUTransferBuffer* p) { SDL_ReleaseGPUTransferBuffer(gpu,p); };
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = target_w*target_h*4;
    const std::unique_ptr<SDL_GPUTransferBuffer,decltype(release)> transfer(SDL_CreateGPUTransferBuffer(gpu,&info),release);
    if (!transfer) return false;
    auto* cmd = SDL_AcquireGPUCommandBuffer(gpu);
    if (!cmd) return false;
    auto* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) { SDL_CancelGPUCommandBuffer(cmd); return false; }
    SDL_GPUTextureRegion src{};
    src.texture = color_texture(&t.target);
    src.w = target_w; src.h = target_h; src.d = 1;
    SDL_GPUTextureTransferInfo dst{};
    dst.transfer_buffer = transfer.get();
    SDL_DownloadFromGPUTexture(copy,&src,&dst);
    SDL_EndGPUCopyPass(copy);
    if (!SDL_SubmitGPUCommandBuffer(cmd) || !SDL_WaitForGPUIdle(gpu)) return false;
    out.resize(size_t(target_w)*target_h);
    auto* mapped = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(gpu,transfer.get(),false));
    if (!mapped) return false;
    for (auto& p : out) { p = rgba(mapped[0],mapped[1],mapped[2],mapped[3]); mapped += 4; }
    SDL_UnmapGPUTransferBuffer(gpu,transfer.get());
    return true;
}

enum phase { cold, hot, changed, repeated, restored, phase_count };
constexpr std::array phase_names{"cold","hot","changed","repeated","restored"};
constexpr std::array mode_names{"full","partial"};
using workload = std::array<runs_t,2>; // Normal, then replacement.
using covers = std::array<std::vector<uint8_t>,2>;

void encode_scene(void* opaque, rvg_t* vg) {
#ifndef TEST_VGUI_SDL3
    // OVG OVER tests the clip bit even with no active clip. Its stencil
    // attachment starts at zero each frame; initialize it before any text.
    auto* cb = static_cast<const request*>(opaque)->cb;
    glm::ivec4 none{0,0,-1,-1};
    cb->set_clip_rect(vg,&none);
    cb->reset_clip(vg,1);
#endif
    encode(opaque,vg);
}

// Get widths and reference coverage in a separate cache so creating the
// oracle (or measuring the incoming string) cannot prewarm any timed trial.
bool prepare(const device& host, std::vector<unsigned char>& font, int count, workload& work, covers& expected) {
    for (int i=0; i<2; ++i) {
        trial t{host}; // Both white references start cold, never sampling an updated resident page.
        if (!t.open(font)) return false;
        work[i] = layout(t.family.get(),count,i!=0);
        if (work[i].size()!=size_t(count)) return SDL_SetError("Card layout failed");
        request plain{t.cb,t.family.get(),work[i],gold,true};
        const ovg_text_atlas_test_options opts{.force_full=true};
        pixels p;
        if (!render(t.canvas,&t.target,true,encode_scene,&plain,false,nullptr,&opts) || !readback(t,p)) return false;
        expected[i].resize(p.size());
        std::transform(p.begin(),p.end(),expected[i].begin(),[](uint32_t px) { return uint8_t(px>>24); });
    }
    return true;
}

struct observed {
    ovg_text_atlas_draw_counts draw;
    ovg_text_atlas_upload_counts upload;
    size_t shape_misses{};
};
struct frame { double host_us{}, drained_us{}; };
using phases = std::array<frame,phase_count>;
using pair_data = std::array<phases,2>;
using observations = std::array<observed,phase_count>;
using verified_pair = std::array<observations,2>;
using readbacks = std::array<pixels,phase_count>;

bool measure(trial& t, const runs_t& runs, bool full, frame& out, observed* verify) {
    request q{t.cb,t.family.get(),runs,gold,false,true,verify ? &verify->shape_misses : nullptr};
    const ovg_text_atlas_test_options opts{.uploads=verify ? &verify->upload : nullptr,.force_full=full};
    auto* draws = verify ? &verify->draw : nullptr;
    const auto start = clock_type::now();
    if (!render(t.canvas,&t.target,true,encode_scene,&q,false,draws,&opts)) return false;
    const auto submitted = clock_type::now();
    if (!SDL_WaitForGPUIdle(t.host.gpu)) return false;
    const auto drained = clock_type::now();
    out.host_us = std::chrono::duration<double,std::micro>(submitted-start).count();
    out.drained_us = std::chrono::duration<double,std::micro>(drained-start).count();
    return true;
}

bool valid(phase step, size_t count, bool full, const observed& f, size_t page_bytes) {
    const bool replace = step==changed || step==repeated;
    const size_t indices = (replace ? 109 : 113)*(count/bank.size())*6;
    const size_t full_copies = step==cold || (step==changed && full) ? 1 : 0;
    const size_t partial_copies = step==changed && !full ? 1 : 0;
    const size_t shape_misses = step==cold ? bank.size() : step==changed ? 1 : 0;
    const auto& u = f.upload;
    if (f.draw.draws==count && f.draw.indices==indices && u.full_copies==full_copies &&
        f.shape_misses==shape_misses && u.partial_copies==partial_copies &&
        (partial_copies ? u.bytes>0 && u.bytes<page_bytes : u.bytes==page_bytes*full_copies)) return true;
    return SDL_SetError("%s/%s: expected %zu/%zu draws/indices, %zu/%zu full/partial, %zu shape misses; "
        "got %zu/%zu, %zu/%zu, %zu misses, %zu B (page %zu B)",full ? "full" : "partial",
        phase_names[step],count,indices,full_copies,partial_copies,shape_misses,
        f.draw.draws,f.draw.indices,u.full_copies,u.partial_copies,f.shape_misses,u.bytes,page_bytes);
}

bool run_trial(const device& host, std::vector<unsigned char>& font, const workload& work,
    int warmup, bool full, phases& out, observations* counters = nullptr, readbacks* images = nullptr) {
    trial t{host};
    if (!t.open(font)) return false;
    const auto& atlas = t.cache->image_cache;
    if (!atlas._data.empty() || !t.cache->glyph_cache.empty()) return SDL_SetError("Trial font cache was not cold");
    const size_t page_bytes = size_t(atlas.width)*atlas.height*4;
    for (phase step : {cold,hot,changed,repeated,restored}) {
        if (step==hot) for (int i=0; i<warmup; ++i) {
            frame discarded;
            observed warm{};
            if (!measure(t,work[0],full,discarded,counters ? &warm : nullptr) ||
                (counters && !valid(hot,work[0].size(),full,warm,page_bytes))) return false;
        }
        const auto& runs = work[step==changed || step==repeated];
        auto* obs = counters ? &(*counters)[step] : nullptr;
        if (!measure(t,runs,full,out[step],obs) || (obs && !valid(step,runs.size(),full,*obs,page_bytes))) return false;
        if (atlas._data.size()!=1) return SDL_SetError("Card trial is no longer a single-page workload");
        if (images && !readback(t,(*images)[step])) return false;
    }
    return true;
}

bool verify(const device& host, std::vector<unsigned char>& font, const workload& work, const covers& ref,
    int warmup, verified_pair& expected) {
    readbacks a,b;
    phases ignored{};
    if (!run_trial(host,font,work,warmup,true,ignored,&expected[0],&a) ||
        !run_trial(host,font,work,warmup,false,ignored,&expected[1],&b)) return false;
    for (int i=0; i<phase_count; ++i)
        if (a[i]!=b[i]) return SDL_SetError("Full/partial GPU readback disagrees at %s",phase_names[i]);
    if (a[cold]!=a[hot] || a[hot]!=a[restored] || a[changed]!=a[repeated])
        return SDL_SetError("Stable or restored text did not reproduce its pixels");
    if (a[hot]==a[changed]) return SDL_SetError("Changing text did not change any pixels");
    if (!matches(a[cold],work[0],ref[0],gold,"cold",true) ||
        !matches(a[changed],work[1],ref[1],gold,"changed",true))
        return SDL_SetError("GPU output disagrees with the independent color/coverage reference");
    for (phase p : {cold,changed}) {
        // Other stages and the other upload mode already match these frames.
        const auto count = work[p==changed].size();
        for (size_t y=count/cols*cell_h; y<target_h; ++y) for (size_t x=0; x<target_w; ++x) {
            if (y/cell_h*cols+x/cell_w>=count && a[p][y*target_w+x]!=0)
                return SDL_SetError("Unused card cell is not transparent at %s (%zu,%zu)",phase_names[p],x,y);
        }
    }
    return true;
}

void json_string(const char* value) {
    std::putchar('"');
    for (const unsigned char c : std::string_view(value)) {
        if (c=='\\' || c=='"') std::printf("\\%c",c);
        else if (c<32) std::printf("\\u%04x",unsigned(c));
        else std::putchar(c);
    }
    std::putchar('"');
}
void metadata(const device& d, const settings& opts) {
    const auto props = SDL_GetGPUDeviceProperties(d.gpu);
    const auto sdl = SDL_GetVersion();
    std::printf("{\"kind\":\"metadata\",\"schema\":1,\"backend\":\"%s\",\"api\":\"vulkan\",\"device\":",backend);
    json_string(SDL_GetStringProperty(props,SDL_PROP_GPU_DEVICE_NAME_STRING,""));
    std::fputs(",\"driver\":",stdout);
    json_string(SDL_GetStringProperty(props,SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING,""));
    std::printf(",\"sdl\":\"%d.%d.%d\",\"harfbuzz\":\"%s\",\"width\":%d,\"height\":%d,\"samples_per_pixel\":1,"
        "\"format\":\"RGBA8_UNORM\",\"font\":\"DejaVuSans.ttf\",\"workload\":\"richtext-cards\",\"warmup\":%d,"
        "\"pairs_per_size\":%d,\"counts_source\":\"separate_untimed_replay\",\"gpu_time_us\":null}\n",
        SDL_VERSIONNUM_MAJOR(sdl),SDL_VERSIONNUM_MINOR(sdl),
        SDL_VERSIONNUM_MICRO(sdl),hb_version_string(),target_w,target_h,opts.warmup,opts.pairs);
}
void print_frame(const frame& f) {
    std::printf("{\"host_us\":%.3f,\"drained_us\":%.3f}",f.host_us,f.drained_us);
}
void print_verified(int labels, const verified_pair& verified) {
    for (int mode=0; mode<2; ++mode) for (int p=0; p<phase_count; ++p) {
        const auto& f = verified[mode][p];
        std::printf("{\"kind\":\"verification\",\"labels\":%d,\"phase\":\"%s\",\"mode\":\"%s\","
            "\"bytes\":%zu,\"full_copies\":%zu,\"partial_copies\":%zu,\"mask_draws\":%zu,\"mask_indices\":%zu,"
            "\"shape_misses\":%zu}\n",labels,phase_names[p],mode_names[mode],f.upload.bytes,f.upload.full_copies,
            f.upload.partial_copies,f.draw.draws,f.draw.indices,f.shape_misses);
    }
}
void distribution(const char* key, std::vector<double>& values) {
    std::sort(values.begin(),values.end());
    const auto n = values.size();
    std::printf("\"%s\":{\"median\":%.3f,\"p95\":%.3f}",key,
        (values[(n-1)/2]+values[n/2])/2,values[(n*95+99)/100-1]); // Nearest rank.
}
void summarize(int labels, const std::vector<pair_data>& data, bool frames) {
    if (frames) for (size_t i=0; i<data.size(); ++i) {
        std::printf("{\"kind\":\"pair\",\"labels\":%d,\"pair\":%zu,\"first\":\"%s\"",labels,i,mode_names[i%2]);
        for (int mode=0; mode<2; ++mode) {
            std::printf(",\"%s\":{",mode_names[mode]);
            for (int p=0; p<phase_count; ++p) {
                std::printf("%s\"%s\":",p ? "," : "",phase_names[p]);
                print_frame(data[i][mode][p]);
            }
            std::putchar('}');
        }
        std::puts("}");
    }
    for (int p=0; p<phase_count; ++p) for (int mode=0; mode<3; ++mode) {
        std::vector<double> host,drained;
        for (const auto& pair : data) {
            const auto& full = pair[0][p];
            const auto& partial = pair[1][p];
            host.push_back(mode==2 ? partial.host_us-full.host_us : pair[mode][p].host_us);
            drained.push_back(mode==2 ? partial.drained_us-full.drained_us : pair[mode][p].drained_us);
        }
        std::printf("{\"kind\":\"summary\",\"labels\":%d,\"phase\":\"%s\",\"mode\":\"%s\",",
            labels,phase_names[p],mode==2 ? "partial_minus_full" : mode_names[mode]);
        distribution("host_us",host);
        std::putchar(',');
        distribution("drained_us",drained);
        std::puts("}");
    }
}

bool compare(const device& host, std::vector<unsigned char>& font, const settings& opts, int count) {
    workload work;
    covers ref;
    verified_pair expected{};
    if (!prepare(host,font,count,work,ref) || !verify(host,font,work,ref,opts.warmup,expected)) return false;
    std::vector<pair_data> pairs(opts.pairs);
    for (int i=0; i<opts.pairs; ++i) for (int j=0; j<2; ++j) {
        const int mode = (i+j)%2;
        if (!run_trial(host,font,work,opts.warmup,mode==0,pairs[i][mode])) return false;
    }
    print_verified(count,expected);
    summarize(count,pairs,opts.frames);
    return true;
}
} // namespace

int main(int argc, char** argv) {
    if (argc==2 && std::string_view(argv[1])=="--help") { usage(stdout); return 0; }
    settings opts;
    if (!parse(argc,argv,opts)) { usage(stderr); return 2; }
    std::ifstream in(VGUI_GRADIENT_CARD_FONT,std::ios::binary);
    std::vector<unsigned char> font((std::istreambuf_iterator<char>(in)),{});
    if (font.empty()) { std::fprintf(stderr,"Could not read bundled card font\n"); return 1; }
    device host;
    if (!host.open()) { std::fprintf(stderr,"%s Vulkan setup failed: %s\n",backend,SDL_GetError()); return 1; }
    metadata(host,opts);
    for (int count : {10,50,200}) {
        if (opts.labels && opts.labels!=count) continue;
        if (!compare(host,font,opts,count)) {
            std::fprintf(stderr,"%s %d-label card benchmark failed: %s\n",backend,count,SDL_GetError());
            return 1;
        }
    }
    std::puts("{\"kind\":\"complete\",\"pixel_checks\":\"passed\"}");
    return std::fflush(stdout)==0 && !std::ferror(stdout) ? 0 : 1;
}
