// --cards subcommand of vgui_text_gradient_bench. Only this executable includes the prototypes.
// No timings from this mode are a substitute for GPU timestamps.
namespace cards {
using route = card_encode::route;
constexpr std::array routes{route::mesh, route::cached, route::mask};
constexpr const char* names[]{"production_mesh", "cached_glyph_mesh", "atlas_alpha"};
constexpr int cols = 8, cell_w = 360, cell_h = 72;
constexpr int target_w = cols * cell_w, target_h = 25 * cell_h;
constexpr int rounds = 3;
struct specimen { const char* text; int size; };
// Exact regular-face titles, captions and body excerpts from vgui_richtext_demo.
// We measure the ordinary body, not the card chrome, wrapping, decorations or emoji.
constexpr std::array<specimen,10> bank{{
    {"IRON ATLAS",52}, {"SOLID",13}, {"METALLIC",13}, {"COLOR EMOJI",13},
    {"01 / TYPOGRAPHY",15}, {"02 / DECORATIONS",15}, {"03 / GLOW",15}, {"04 / AUTO WRAP",15},
    {"Dotted / Dashed / Wavy",23}, {"After the hard break.",17}
}};
constexpr specimen incoming{"Warm + Cool + caf\xc3\xa9",23};
struct card_run { const char* text; int size; float x,y; int paint_width,baseline; };
using runs_t = std::vector<card_run>;
using brush_t = std::array<ovg_text_gradient_stop,6>;
constexpr brush_t gold{{{0,0xFF225EADu},{.28f,0xFF89D9FFu},{.45f,0xFFE0F8FFu},
    {.53f,0xFF2B568Bu},{.72f,0xFF3895D7u},{1,0xFF9AD6FFu}}};
brush_t paint_at(int phase) {
    auto brush = gold;
    const int f = phase % 31; // Gold -> channel-rotated tint; both modes start on the same paint.
    for (auto& stop : brush) {
        const auto c = stop.color;
        const auto mix = [f,c](int a, int b) { return uint8_t((((c >> a) & 255)*(30-f) + ((c >> b) & 255)*f + 15)/30); };
        stop.color = rgba(mix(0,16),mix(8,0),mix(16,8));
    }
    return brush;
}
// Reference endpoints are literal ABGR values, independent of the animated brush builder.
brush_t reference_paint(int phase) {
    constexpr uint32_t rotated[]{0xff5ead22,0xffd9ff89,0xfff8ffe0,0xff568b2b,0xff95d738,0xffd6ff9a};
    auto brush=gold;
    const double t=(phase%31)/30.;
    for (size_t i=0;i<brush.size();++i) {
        uint32_t color=0xff000000u;
        for (int shift : {0,8,16}) {
            const auto a=channel(gold[i].color,shift), b=channel(rotated[i],shift);
            color|=uint32_t(std::lround(a+(double(b)-a)*t))<<shift;
        }
        brush[i].color=color;
    }
    return brush;
}
runs_t layout(font_familys_t* family, int count, bool replace_last) {
    runs_t runs;
    for (int i=0; i<count; ++i) {
        auto [text,size] = replace_last && i%bank.size()==bank.size()-1 ? incoming : bank[i%bank.size()];
        int pw = static_cast<int>(vg_measure_text_width(family,size,text,static_cast<int>(std::strlen(text))));
        if (pw <= 0 || pw > cell_w-12) {
            std::fprintf(stderr,"Specimen '%s' does not fit its benchmark cell (%d px)\n",text,pw);
            return {};
        }
        runs.push_back({text,size,float(i%cols*cell_w+6),float(i/cols*cell_h+3),pw,
            static_cast<int>(vg_get_font_metrics(family, float(size)).ascent)});
    }
    return runs;
}
struct ovg_request {trial& t; const runs_t& runs; const brush_t& paint; bool plain;};
void encode_ovg(void* opaque, rvg_t* vg) {
    const auto& [t,runs,paint,plain] = *static_cast<const ovg_request*>(opaque);
    const ovg_text_gradient brush{{0,0},{1,0},paint};
    for (const auto& r : runs) {
        text_st_t text{}; text.pos={r.x,r.y}; text.text=r.text; text.text_len=-1;
        text_style_t st{}; st.family=t.family.get(); st.fontsize=float(r.size); st.color=0xffffffff;
        text_box_rt box{}; box.rc.z=r.paint_width; box.baseline=r.baseline;
        if (plain) t.cb->add_text(vg,&text,&st,&box);
        else ovg_add_text_gradient(vg,&text,&st,&box,&brush);
    }
}
struct oracle {
    std::vector<uint8_t> mesh_alpha, mask_alpha;
    size_t ink_glyphs{};
    bool init(trial& t, const runs_t& runs, size_t expected_glyphs) {
        auto white = gold;
        for (auto& stop : white) stop.color=0xffffffff;
        for (bool plain : {false,true}) {
            ovg_request q{t,runs,white,plain}; metrics m{};
            if (!vgpu_text_gradient_render_sdl3_measured(t.canvas,&t.target,true,encode_ovg,&q,m) ||
                m.primary_draws != (plain ? m.atlas_draws : m.gradient_draws) || !m.primary_draws) {
                std::fprintf(stderr,"Reference failed: plain=%d actual draws=%zu atlas=%zu gradient=%zu\n",
                    int(plain),m.primary_draws,m.atlas_draws,m.gradient_draws);
                return false;
            }
            if (!plain) {
                ink_glyphs=m.gradient_draws;
                if (ink_glyphs!=expected_glyphs) {
                    std::fprintf(stderr,"Expected %zu visible specimen glyphs, got %zu\n",expected_glyphs,ink_glyphs);
                    return false;
                }
            }
            std::vector<uint32_t> pixels;
            if (!readback(t,pixels)) return false;
            auto& alpha=plain ? mask_alpha : mesh_alpha;
            alpha.resize(pixels.size());
            for (size_t i=0;i<pixels.size();++i) alpha[i]=uint8_t(pixels[i]>>24);
        }
        return true;
    }
};

// Independent paint oracle: ideal six-stop linear-light gradient over the white
// OVG mesh/white legacy atlas coverage, not another render with the prototype shader.
uint32_t expected_color(const brush_t& brush, double u) {
    u=std::clamp(u,0.,1.);
    size_t i=1;
    while (i+1<brush.size() && u>brush[i].offset) ++i;
    const double t=(u-brush[i-1].offset)/(brush[i].offset-brush[i-1].offset);
    uint32_t c=0xff000000;
    for(int shift : {0,8,16}) c |= uint32_t(expected_gray(channel(brush[i-1].color,shift),channel(brush[i].color,shift),t))<<shift;
    return c;
}
bool matches(const std::vector<uint32_t>& pixels, route path, const runs_t& runs, const oracle& ref,
             const brush_t& brush, bool diagnose=true) {
    const auto& alpha=path==route::mask ? ref.mask_alpha : ref.mesh_alpha;
    for (size_t j=0;j<runs.size();++j) {
        const auto& r=runs[j]; const int left=int(j%cols)*cell_w, top=int(j/cols)*cell_h;
        std::array<uint32_t,cell_w> ramp;
        for (int x=0;x<cell_w;++x) ramp[x]=expected_color(brush,(left+x+.5-r.x)/r.paint_width);
        int ink=0, error=0, alpha_edges=0;
        for(int y=top;y<top+cell_h;++y) for(int x=0;x<cell_w;++x) {
            const auto index=size_t(y)*target_w+left+x;
            const auto a=alpha[index]; const uint32_t p=pixels[index], color=ramp[x];
            if (a) ++ink;
            if (a>8 && a<247) ++alpha_edges;
            if (!a && !p) continue;
            const auto pm=[a,color](int shift){return (channel(color,shift)*a+127)/255;};
            if (!near_pixel(p,rgba(pm(0),pm(8),pm(16),a),3)) ++error;
        }
        // A rare triangle boundary can flip when moving a local cached mesh by
        // an integer translation; never tolerate lost labels or a changed tint.
        if (ink<10 || (path==route::mask && alpha_edges<3) || error>(path==route::cached ? (std::max)(1,ink/1000) : 0)) {
            if (diagnose) std::fprintf(stderr,"Card pixel mismatch %s #%zu '%s': %d / %d ink, %d fractional pixels\n",
                names[int(path)],j,r.text,error,ink,alpha_edges);
            return false;
        }
    }
    return true;
}

struct workload {
    runs_t normal, extra;
    oracle base, novel;

    bool prepare(const device& host, std::vector<unsigned char>& font, int count) {
        trial ref(host);
        if (!ref.open(font, target_w, target_h)) return false;
        normal = layout(ref.family.get(), count, false);
        extra = layout(ref.family.get(), count, true);
        hb_codepoint_t accent{};
        if (!hb_font_get_nominal_glyph(ref.family->familys[0]->font, 0xe9, &accent) || !accent) return false;
        // 113 non-space glyphs per dictionary, 109 after replacing its last line (18 -> 14).
        return !normal.empty() && !extra.empty() && base.init(ref, normal, 113*count/10) && novel.init(ref, extra, 109*count/10);
    }
};

struct frame_data {
    double encode{},submit{},total{},drained{};
    size_t draws{}, geometry{}, uniforms{}, atlas_live{}, upload{}, shape_misses{}, cached_misses{}, mesh_bytes{}, glyphs{}, cpu_atlas{}, staging{}, atlas_copies{}, atlas_shadow{}, atlas_log{}, atlas_writes{};
};
using clock = std::chrono::steady_clock;
double micros(clock::duration d) {return std::chrono::duration<double,std::micro>(d).count();}
struct pipeline {
    trial& t; route path;
    card_encode::encoder encoder;
    card_gpu::renderer gpu;
    card_gpu::scene scene;
    bool observe_writes = false;
    pipeline(trial& t,route p):t(t),path(p),encoder(t.family.get()){}
    bool init(card_gpu::atlas_upload mode = card_gpu::atlas_upload::full_page) {
        observe_writes = mode==card_gpu::atlas_upload::recorded_writes;
        return path==route::mesh || gpu.open(t.host.gpu,target_w,target_h,mode);
    }
    static void note_write(void* user, ovg_image_data* page, int x, int y, int w, int h) noexcept {
        auto& self = *static_cast<pipeline*>(user);
        std::shared_ptr<const uint64_t> revision;
        // Observe only this trial's font cache. It owns its page keys for the
        // lifetime of the renderer; no clear/resize or other writers in this trial.
        if (self.t.cache->image_cache.retain(page, &revision))
            self.gpu.note_write(page, *revision, x, y, w, h);
    }
    bool build_scene(const runs_t& runs, card_encode::stats& e) {
        if (!observe_writes) return encoder.build(path,runs,scene,e);
        const ovg::scoped_atlas_writes scope(note_write, this);
        return encoder.build(path,runs,scene,e);
    }
    bool render(const runs_t& runs,const brush_t& paint,frame_data& f) {
        const auto start=clock::now();
        if (path==route::mesh) {
            ovg_request req{t,runs,paint,false}; metrics m{};
            if (!vgpu_text_gradient_render_sdl3_measured(t.canvas,&t.target,true,encode_ovg,&req,m)) return false;
            f.total=micros(clock::now()-start); f.submit=m.submit_host_us; f.encode=m.encode_us;
            f.draws=m.primary_draws; f.glyphs=m.gradient_draws; f.shape_misses=m.shape_misses;
            f.geometry=m.vertex_payload_bytes+m.index_payload_bytes;
            f.uniforms=m.vertex_uniform_bytes+m.fragment_uniform_bytes;
            f.atlas_live=m.gpu_atlas_nominal_bytes; f.upload=m.atlas_upload_bytes;
        } else {
            card_encode::stats e{}; card_gpu::stats g{};
            if (!build_scene(runs,e)) { std::fprintf(stderr,"prototype encode failed\n"); return false; }
            const auto packed=clock::now();
            if (!gpu.submit(vgpu_fbo_color_texture(&t.target),scene,paint,g)) { std::fprintf(stderr,"prototype submit failed: %s\n",SDL_GetError()); return false; }
            const auto end=clock::now(); f.encode=micros(packed-start); f.submit=micros(end-packed); f.total=micros(end-start);
            f.draws=g.draws; f.geometry=g.geometry_bytes; f.uniforms=g.uniform_bytes;
            f.atlas_live=g.atlas_live_bytes; f.upload=g.atlas_upload_bytes; f.shape_misses=e.shape_misses;
            f.staging=g.staging_capacity_bytes;
            f.atlas_copies=g.atlas_copies; f.atlas_shadow=g.atlas_shadow_bytes;
            f.atlas_log=g.atlas_log_bytes; f.atlas_writes=g.atlas_merged_writes;
            f.cached_misses=e.cached_misses; f.mesh_bytes=e.cached_vertex_bytes+e.cached_index_bytes;
            f.glyphs=path==route::mask ? e.mask_glyphs : e.cached_hits+e.cached_misses;
        }
        if (!SDL_WaitForGPUIdle(t.host.gpu)) return false;
        f.drained=micros(clock::now()-start);
        f.cpu_atlas=t.cpu_font_atlas_bytes(); // Outside both clocks.
        return true;
    }
};
struct results { std::vector<frame_data> cold,hot,intro,repeat; };
bool one_case(const device& host,std::vector<unsigned char>& font,const settings& opts, route path,bool animate,
    const runs_t& normal,const runs_t& extra,const oracle& base,const oracle& novel,results& out,int round) {
    trial t(host); if (!t.open(font,target_w,target_h)) return false;
    pipeline pipe(t,path); if(!pipe.init()) return false;
    std::vector<uint32_t> pixels;
    const auto frame=[&](const runs_t& runs,const oracle& oracle,int phase,frame_data& f,int verify_phase) {
        const auto paint=paint_at(phase);
        if (!pipe.render(runs,paint,f)) return false;
        if (f.glyphs!=oracle.ink_glyphs || f.draws!=(path==route::mesh ? f.glyphs : runs.size()) || !f.geometry || !f.uniforms) {
            std::fprintf(stderr,"unexpected route %s draws=%zu glyphs=%zu expected_ink=%zu geo=%zu uniforms=%zu\n",names[int(path)],f.draws,f.glyphs,oracle.ink_glyphs,f.geometry,f.uniforms); return false;
        }
        return verify_phase<0 || (readback(t,pixels) && matches(pixels,path,runs,oracle,reference_paint(verify_phase)));
    };
    for (int i=0;i<=opts.warmup+opts.samples;++i) {
        frame_data f;
        const bool verify=i==opts.warmup+opts.samples || (round==0 && i==0);
        if (!frame(normal,base,animate ? i : 0,f,verify ? (animate ? i : 0) : -1)) return false;
        if (f.shape_misses!=(i==0 ? bank.size() : 0) || (i && (f.upload || f.cached_misses)) ||
            ((path==route::mask)!=(f.atlas_live!=0)) || ((path==route::cached)!=(f.mesh_bytes!=0))) return false;
        if (!i) out.cold.push_back(f);
        else if (i>opts.warmup) out.hot.push_back(f);
    }
    // Distinct paint checks do not share timed samples or depend on their last phase.
    if (round==0 && animate) {
        frame_data f;
        if (!frame(normal,base,30,f,30) || matches(pixels,path,normal,base,gold,false) ||
            !frame(normal,base,0,f,0)) return false; // A frozen image must fail the other paint.
    }
    for (int i=0;i<2;++i) {
        frame_data f;
        if (!frame(extra,novel,animate ? 27-i : 0,f,round==0 ? (animate ? 27-i : 0) : -1) || f.shape_misses!=size_t(i==0) ||
            ((path==route::mask && !i)!=(f.upload>0)) || ((path==route::cached && !i)!=(f.cached_misses>0))) return false;
        (i ? out.repeat : out.intro).push_back(f);
    }
    return true;
}
void summary(const char* phase,const std::vector<frame_data>& samples) {
    std::vector<double> encode,submit,total,drained;
    for(auto& s:samples) {encode.push_back(s.encode);submit.push_back(s.submit);total.push_back(s.total);drained.push_back(s.drained);}
    const auto& f=samples.front();
    std::printf("\"%s\":{\"n\":%zu,",phase,samples.size());
    print_distribution("host_us",total); std::putchar(','); print_distribution("encode_us",encode); std::putchar(','); print_distribution("submit_us",submit);
    std::putchar(',');print_distribution("queue_drained_us",drained);
    std::printf(",\"draws\":%zu,\"glyphs\":%zu,\"shape_misses\":%zu,\"mesh_misses\":%zu,\"geometry_B\":%zu,\"uniform_B\":%zu,\"gpu_atlas_B\":%zu,\"atlas_upload_B\":%zu,\"cpu_mesh_B\":%zu,\"cpu_font_atlas_B\":%zu,\"prototype_staging_B\":",f.draws,f.glyphs,f.shape_misses,f.cached_misses,f.geometry,f.uniforms,f.atlas_live,f.upload,f.mesh_bytes,f.cpu_atlas);
    if (f.staging) std::printf("%zu}",f.staging); else std::fputs("null}",stdout);
}

constexpr const char* upload_names[] = {"full_page", "dirty_bounds", "recorded_writes"};
enum atlas_phase { cold_page, new_text, repeated_text, restored_text, atlas_phase_count };
constexpr const char* phase_names[] = {"first", "new_text", "repeat", "restore"};
using atlas_trial = std::array<frame_data, atlas_phase_count>;

bool check_writer_bounds() {
    image_cache_cx cache;
    cache.resize(16,12);
    glm::ivec2 pos{};
    auto* page = cache.push_cache_size({2,2}, &pos);
    std::shared_ptr<const uint64_t> revision;
    if (!page || !cache.retain(page, &revision)) return SDL_SetError("Could not create atlas writer probe page");
    const auto before = *revision;
    struct observed {
        image_cache_cx& cache;
        ovg_image_data* page{};
        uint64_t revision{};
        std::array<int,4> rect{};
        unsigned calls{}, last_alpha{};
    } event{cache};
    const auto report = [](void* user, ovg_image_data* page, int x, int y, int w, int h) noexcept {
        auto& e = *static_cast<observed*>(user);
        ++e.calls;
        e.page = page;
        e.rect = {x,y,w,h};
        std::shared_ptr<const uint64_t> revision;
        if (e.cache.retain(page, &revision)) e.revision = *revision;
        e.last_alpha = page->data[page->width*page->height-1] >> 24;
    };
    const uint8_t src[] = {41,83,127,255, 99,99,99,99, 55,55,55,55};
    {
        const ovg::scoped_atlas_writes scope(report, &event);
        if (cache.push_cache_size({2,2}, &pos) != page) return SDL_SetError("Atlas writer probe changed page");
        rgba_copy2gray_mul(page, 14,11,4,3, src,4,false);
    }
    // Right and bottom clipping, callback after the actual write; the page and
    // live revision are obtained through the same retain path as the benchmark.
    if (event.calls != 1 || event.page != page || event.revision != before+1 ||
        event.rect != std::array{14,11,2,1} || event.last_alpha != 83 ||
        page->data[11*16+13] != 0 || page->data[10*16+14] != 0)
        return SDL_SetError("Atlas writer did not report the exact clipped, committed region");
    rgba_copy2gray_mul(page, 0,0,4,3, src,4,false);
    return event.calls == 1 || SDL_SetError("Atlas writer scope remained active after destruction");
}

bool check_successive_updates(const device& host, std::vector<unsigned char>& font, card_gpu::atlas_upload mode) {
    // Tiny real GPU probe. Sample every texel exactly once, including erasure.
    constexpr uint32_t w = 8, h = 7, stride = 10, extent = 16;
    trial t(host);
    if (!t.open(font, extent, extent)) return false;
    card_gpu::renderer gpu;
    if (!gpu.open(host.gpu, extent, extent, mode)) return false;
    vg_image_t key{};
    std::array<uint32_t, stride*h> pixels{};
    pixels[0] = 0xff000000u;
    pixels[7 + (h-1)*stride] = 0xe0000000u;
    card_gpu::scene s;
    s.vertices = {{0,0,0,0}, {w,0,1,0}, {w,h,1,1}, {0,h,0,1}};
    s.indices = {0,1,2,2,3,0};
    s.batches = {{0,6,0,float(w),&key}};
    s.pages = {{&key,pixels.data(),w,h,stride*4,0}};
    std::vector<uint32_t> read;
    const auto frame = [&](uint64_t revision, size_t upload) {
        s.pages[0].revision = revision;
        card_gpu::stats f;
        if (!gpu.submit(vgpu_fbo_color_texture(&t.target), s, gold, f) || !SDL_WaitForGPUIdle(host.gpu)) return false;
        if (f.atlas_upload_bytes != upload || f.atlas_copies != size_t(upload != 0))
            return SDL_SetError("Atlas revision %llu copied %zu B, expected %zu B",
                static_cast<unsigned long long>(revision), f.atlas_upload_bytes, upload);
        if (!readback(t, read)) return false;
        for (uint32_t y = 0; y < extent; ++y) for (uint32_t x = 0; x < extent; ++x) {
            const auto want = x < w && y < h ? pixels[y*stride+x] >> 24 : 0;
            if (read[y*extent+x] >> 24 != want)
                return SDL_SetError("Atlas revision %llu has wrong alpha at (%u,%u)",
                    static_cast<unsigned long long>(revision), x, y);
        }
        return true;
    };
    if (!frame(1, w*h*4)) return false;
    pixels[2+3*stride] = 0x21000000u;
    gpu.note_write(&key, 2, 2,3,1,1);
    pixels[5+4*stride] = 0xb1000000u;
    gpu.note_write(&key, 3, 5,4,1,1);
    if (!frame(3, 4*2*4)) return false; // bounding rectangle for both writes
    pixels[2+3*stride] = 0;
    gpu.note_write(&key, 4, 2,3,1,1);
    if (!frame(4, 4)) return false; // only the first edit is reverted
    if (mode == card_gpu::atlas_upload::recorded_writes) {
        pixels[1] = 0x71000000u; // revision 5 outside the scope: must not upload only revision 6
        pixels[1+stride] = 0x65000000u;
        gpu.note_write(&key, 6, 1,1,1,1);
        if (!frame(6, w*h*4) || !frame(6, 0)) return false;
        pixels[1] = 0;
        gpu.note_write(&key, 7, 1,0,1,1);
        if (!frame(7, 4)) return false; // full fallback didn't disable subsequent partial updates
        pixels[1] = 0xac000000u;
        gpu.note_write(&key, 8, 1,0,1,1);
        vg_image_t other{};
        for (uint64_t n = 1; n <= 128; ++n) gpu.note_write(&other, n, 0,0,1,1);
        return frame(8, w*h*4) && frame(8, 0); // bounded log overwrote revision 8
    }
    pixels[w+3*stride] = 0xffffffffu; // stride padding is not part of the texture
    return frame(6, 0) && frame(6, 0);
}

bool run_atlas_trial(const device& host, std::vector<unsigned char>& font, const workload& work,
                     int warmup, card_gpu::atlas_upload mode, atlas_trial& data,
                     std::vector<uint32_t>* changed_pixels = nullptr) {
    trial t(host);
    if (!t.open(font, target_w, target_h)) return false;
    pipeline pipe(t, route::mask);
    if (!pipe.init(mode)) return false;

    const bool delta = mode != card_gpu::atlas_upload::full_page;
    const bool snapshot = mode == card_gpu::atlas_upload::dirty_bounds;
    const bool logged = mode == card_gpu::atlas_upload::recorded_writes;
    std::vector<uint32_t> before, after;
    const auto frame = [&](const runs_t& runs, const oracle& expected, frame_data& f, size_t misses) {
        return pipe.render(runs, gold, f) && f.shape_misses == misses &&
            f.glyphs == expected.ink_glyphs && f.draws == runs.size() && f.geometry && f.uniforms &&
            f.atlas_live == f.cpu_atlas && f.atlas_live &&
            (snapshot ? f.atlas_shadow >= f.atlas_live : !f.atlas_shadow) && (logged == bool(f.atlas_log));
    };
    const auto& [normal, extra, base, novel] = work;
    const auto transfer_error = [&](const char* phase, const frame_data& f) {
        return SDL_SetError("%s %s: copied %zu B in %zu calls for a %zu B atlas",
            upload_names[int(mode)], phase, f.upload, f.atlas_copies, f.atlas_live);
    };
    if (!frame(normal, base, data[cold_page], bank.size())) return false;
    if (data[cold_page].upload != data[cold_page].atlas_live || data[cold_page].atlas_copies != 1)
        return transfer_error(phase_names[cold_page], data[cold_page]);
    for (int i = 0; i < warmup; ++i) {
        frame_data f;
        if (!frame(normal, base, f, 0)) return false;
        if (f.upload || f.atlas_copies) return transfer_error("warmup", f);
    }
    if (changed_pixels && (!readback(t, before) || !matches(before, route::mask, normal, base, gold))) return false;
    auto& change = data[new_text];
    if (!frame(extra, novel, change, 1)) return false;
    if (change.atlas_copies != 1 ||
        change.atlas_live != data[cold_page].atlas_live || !change.upload ||
        (delta ? change.upload >= change.atlas_live : change.upload != change.atlas_live) ||
        (logged != bool(change.atlas_writes)))
        return transfer_error(phase_names[new_text], change);
    if (changed_pixels && (!readback(t, *changed_pixels) ||
        !matches(*changed_pixels, route::mask, extra, novel, gold))) return false;
    if (!frame(extra, novel, data[repeated_text], 0)) return false;
    if (data[repeated_text].upload || data[repeated_text].atlas_copies)
        return transfer_error(phase_names[repeated_text], data[repeated_text]);
    if (changed_pixels) {
        if (!readback(t, after)) return false;
        if (after != *changed_pixels) return SDL_SetError("Redrawing new text changed the pixels");
    }
    if (!frame(normal, base, data[restored_text], 0)) return false;
    if (data[restored_text].upload || data[restored_text].atlas_copies)
        return transfer_error(phase_names[restored_text], data[restored_text]);
    if (changed_pixels) {
        if (!readback(t, after)) return false;
        if (before != after) return SDL_SetError("The atlas update damaged previously drawn glyphs");
    }
    return true;
}

bool compare_atlas_uploads(const device& host, std::vector<unsigned char>& font, const settings& opts,
                           int count, const workload& work, card_gpu::atlas_upload incremental) {
    using mode = card_gpu::atlas_upload;
    const std::array modes{mode::full_page, incremental};
    std::array<atlas_trial, 2> verified{};
    {
        std::vector<uint32_t> a, b;
        // Use a dedicated readback pair so downloads don't interrupt timed trials.
        if (!run_atlas_trial(host, font, work, opts.warmup, modes[0], verified[0], &a) ||
            !run_atlas_trial(host, font, work, opts.warmup, modes[1], verified[1], &b)) return false;
        if (a != b) return SDL_SetError("Full and partial atlas uploads differed in final RGBA pixels");
    }
    std::array<std::array<std::vector<frame_data>, atlas_phase_count>, 2> timings;
    std::vector<double> host_delta, drained_delta;
    for (int i = 0; i < opts.samples; ++i) {
        std::array<atlas_trial, 2> pair{};
        for (int j = 0; j < 2; ++j) {
            const auto k = (i + j) % 2;
            if (!run_atlas_trial(host, font, work, opts.warmup, modes[k], pair[k])) return false;
            for (size_t p = 0; p < pair[k].size(); ++p) {
                const auto& f = pair[k][p];
                if (f.upload != verified[k][p].upload || f.atlas_copies != verified[k][p].atlas_copies ||
                    f.atlas_writes != verified[k][p].atlas_writes)
                    return SDL_SetError("Atlas transfer changed between equivalent trials");
                timings[k][p].push_back(f);
            }
        }
        const auto& a = pair[0][new_text];
        const auto& b = pair[1][new_text];
        host_delta.push_back(b.total - a.total);
        drained_delta.push_back(b.drained - a.drained);
        if (opts.frames) {
            std::printf("{\"kind\":\"atlas_pair\",\"labels\":%d,\"pair\":%d,\"first_mode\":\"%s\","
                "\"incremental_mode\":\"%s\","
                "\"full_host_us\":%.3f,\"dirty_host_us\":%.3f,\"full_drained_us\":%.3f,\"dirty_drained_us\":%.3f}\n",
                count, i, upload_names[int(modes[i%2])], upload_names[int(incremental)], a.total, b.total, a.drained, b.drained);
        }
    }
    for (size_t k = 0; k < timings.size(); ++k) {
        const auto& change = verified[k][new_text];
        std::printf("{\"kind\":\"atlas_case\",\"labels\":%d,\"mode\":\"%s\",\"new_text_copy_calls\":%zu,"
            "\"shadow_B\":%zu,\"write_log_B\":%zu,\"merged_writes\":%zu",
            count, upload_names[int(modes[k])], change.atlas_copies, change.atlas_shadow, change.atlas_log, change.atlas_writes);
        for (size_t p = 0; p < timings[k].size(); ++p) {
            std::putchar(',');
            summary(phase_names[p], timings[k][p]);
        }
        std::puts("}");
    }
    std::printf("{\"kind\":\"atlas_paired_delta\",\"labels\":%d,\"direction\":\"dirty_minus_full\",\"incremental_mode\":\"%s\",",
        count, upload_names[int(incremental)]);
    print_distribution("host_us", host_delta);
    std::putchar(',');
    print_distribution("queue_drained_us", drained_delta);
    std::puts("}");
    return true;
}
} // namespace cards

bool run_gradient_cards(const device& host,std::vector<unsigned char>& font,const settings& opts) {
    using namespace cards;
    const bool atlas_pair = opts.atlas!=atlas_check::none;
    const auto incremental = opts.atlas==atlas_check::writes
        ? card_gpu::atlas_upload::recorded_writes : card_gpu::atlas_upload::dirty_bounds;
    auto props=SDL_GetGPUDeviceProperties(host.gpu);
    std::printf("{\"kind\":\"metadata\",\"workload\":\"richtext-cards\",\"device\":"); json_string(SDL_GetStringProperty(props,SDL_PROP_GPU_DEVICE_NAME_STRING,""));
    std::printf(",\"driver\":");json_string(SDL_GetStringProperty(props,SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING,""));
    std::fputs(",\"font\":\"bundled DejaVuSans.ttf\",\"workset\":\"10 repeated ordinary text excerpts; 13-52 px\","
        "\"target\":\"RGBA8_UNORM 1x\",\"mask\":\"nearest BGRA8 atlas alpha (not R8)\",\"sdl_version\":",stdout);
    std::printf("%d,\"harfbuzz_version\":",SDL_GetVersion()); json_string(hb_version_string());
    std::printf(",\"width\":%d,\"height\":%d,\"warmup\":%d,\"samples\":%d,\"rounds\":%d,\"gpu_time_us\":null",
        target_w,target_h,opts.warmup,opts.samples,atlas_pair ? opts.samples : rounds);
    if (atlas_pair) std::printf(",\"experiment\":\"%s\",\"samples_unit\":\"pairs\"",
        opts.atlas==atlas_check::writes ? "atlas_writes" : "atlas_updates");
    std::puts("}");
    if (opts.atlas==atlas_check::writes && !check_writer_bounds()) {
        std::fprintf(stderr,"Clipped atlas writer probe failed: %s\n",SDL_GetError());
        return false;
    }
    if (atlas_pair && !check_successive_updates(host,font,incremental)) {
        std::fprintf(stderr,"Successive atlas revisions failed: %s\n",SDL_GetError());
        return false;
    }
    for (int count : {10,50,200}) {
        if (opts.labels && opts.labels!=count) continue;
        workload work;
        if (!work.prepare(host,font,count)) return false;
        if (atlas_pair) {
            if (!compare_atlas_uploads(host,font,opts,count,work,incremental)) {
                std::fprintf(stderr,"Atlas update comparison failed for %d labels: %s\n",count,SDL_GetError());
                return false;
            }
            continue;
        }
        const auto& [normal,extra,base,novel] = work;
        std::array<std::array<results,3>,2> collected;
        for(int round=0;round<rounds;++round) for(int m=0;m<2;++m) for(int k=0;k<3;++k) {
            const int motion=(round+m)%2; auto r=routes[(round+k)%3];
            if(!one_case(host,font,opts,r,motion!=0,normal,extra,base,novel,collected[motion][int(r)],round)) {
                std::fprintf(stderr,"Failed %d labels %s %s round %d: %s\n",count,names[int(r)],motion?"animated":"fixed",round,SDL_GetError());return false; }
        }
        for(int motion=0;motion<2;++motion) for(auto r:routes) {
            auto& v=collected[motion][int(r)];
            std::printf("{\"kind\":\"case\",\"labels\":%d,\"path\":\"%s\",\"motion\":\"%s\",",count,names[int(r)],motion?"animated":"fixed");
            summary("first",v.cold);std::putchar(',');summary("hot",v.hot);std::putchar(',');summary("new_text",v.intro);std::putchar(',');summary("repeat",v.repeat);std::puts("}");
            if(opts.frames) for(auto& f:v.hot) std::printf("{\"kind\":\"hot_frame\",\"labels\":%d,\"path\":\"%s\",\"motion\":\"%s\",\"host_us\":%.3f,\"encode_us\":%.3f,\"submit_us\":%.3f,\"queue_drained_us\":%.3f}\n",count,names[int(r)],motion?"animated":"fixed",f.total,f.encode,f.submit,f.drained);
        }
    }
    std::puts("{\"kind\":\"complete\",\"pixel_checks\":\"passed\"}"); return true;
}
