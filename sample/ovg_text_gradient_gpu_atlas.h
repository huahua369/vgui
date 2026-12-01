// Included by ovg_text_gradient_gpu_test.cpp after its shared pixel helpers.
namespace atlas_partial_test {

constexpr int width = 416, height = 120, sheet = 192;
constexpr size_t sheet_bytes = size_t(sheet) * sheet * 4;
constexpr std::array white_stops{ovg_text_gradient_stop{0,0xffffffffu}, ovg_text_gradient_stop{1,0xffffffffu}};
constexpr ovg_text_gradient white{{0,0},{1,0},white_stops,true};
using counts = ovg_text_atlas_upload_counts;
using draw_fn = std::function<void(scene&)>;

struct offscreen {
    vg_fbo_t fbo;
    explicit offscreen(renderer_t* ctx, int w = width, int h = height)
#ifdef TEST_VGUI_SDL3
        : fbo(vgpu_create_fbo(ctx,w,h)) { fbo.clear = true; }
#else
        : fbo(new_vgfbo_sdl3(ctx,w,h)) {}
#endif
    ~offscreen() { if (fbo.ctx) destroy_fbo(&fbo); }
    offscreen(const offscreen&) = delete;
    offscreen& operator=(const offscreen&) = delete;
};

bool submit(probe& p, vg_fbo_t& target, const draw_fn& draw, const ovg_text_atlas_test_options& options)
{
    struct request { ovg_ctx_cb* cb; const draw_fn& draw; } req{p.cb,draw};
    p.canvas->width = target.width;
    p.canvas->height = target.height;
    return render_gradient(p.canvas,&target,true,[](void* user, rvg_t* vg) {
        const auto& r = *static_cast<const request*>(user);
        scene s{r.cb,vg};
        s.matrix(glm::mat3x2(1));
        s.opacity(1);
        s.unclip();
        r.draw(s);
    },&req,false,nullptr,&options);
}

bool read(probe& p, vg_fbo_t& target, frame& pixels, const char* label)
{
    // probe::read selects p.fbo; this is just a borrowed view, not an owner.
    struct restore_target {
        probe& p;
        vg_fbo_t saved;
        ~restore_target() { p.fbo = saved; }
    } restore{p,p.fbo};
    p.fbo = target;
    return check(p.read(pixels,width,height),label,"read back target and wait for its download fence");
}

bool copied(const char* label, const counts& actual, size_t full, size_t partial, size_t bytes)
{
    if (actual.full_copies == full && actual.partial_copies == partial && actual.bytes == bytes) return true;
    std::fprintf(stderr,"  atlas copies full/partial/bytes: %zu/%zu/%zu, expected %zu/%zu/%zu\n",
        actual.full_copies,actual.partial_copies,actual.bytes,full,partial,bytes);
    return check(false,label,"encoded SDL atlas copy counts and payload bytes");
}

struct comparison {
    probe& p;
    vg_fbo_t& control;

    bool full(const char* label, const draw_fn& draw, frame& pixels, size_t pages, size_t page_bytes = sheet_bytes)
    {
        counts uploads{};
        const ovg_text_atlas_test_options options{.uploads=&uploads,.force_full=true};
        return check(submit(p,control,draw,options),label,SDL_GetError()) &&
            copied(label,uploads,pages,0,pages*page_bytes) && read(p,control,pixels,label);
    }

    bool paired(const char* label, vg_fbo_t& target, const draw_fn& draw, frame& pixels, counts& uploads,
        size_t control_pages, size_t page_bytes = sheet_bytes)
    {
        uploads = {};
        const ovg_text_atlas_test_options options{.uploads=&uploads};
        frame full_pixels;
        if (!check(submit(p,target,draw,options),label,SDL_GetError()) || !read(p,target,pixels,label) ||
            !full(label,draw,full_pixels,control_pages,page_bytes)) return false;
        patch_equal(pixels,full_pixels,label,0,0,width,height);
        return true;
    }
};

ovg::atlas_page_ref tracked_page(const fixture& font, const char* label)
{
    const auto& cache = font.cache->image_cache;
    if (!check(cache._data.size() == 1,label,"all tested writes stay on a single source atlas page")) return {};
    auto page = ovg::retain_atlas_page(cache,cache._data.front());
    if (!check(page.image && page.changes && page.changes->revision() &&
        page.image->width == sheet && page.image->height == sheet,label,"retain the expected BGRA page and journal")) return {};
    return page;
}

size_t dirty_bytes(const ovg::atlas_page_ref& page, uint64_t prior)
{
    const auto r = page.changes->region_since(prior,page.changes->revision());
    return r ? size_t(r->w)*r->h*4 : 0;
}

bool partial(const char* label, const counts& uploads, size_t bytes)
{
    return check(bytes > 0 && bytes < sheet_bytes,label,"tracked rectangle is nonempty and smaller than the full page") &&
        copied(label,uploads,0,1,bytes);
}

constexpr std::array sizes{32,44,56,68};
constexpr glm::vec2 origin(int i) { return {24.f + 96*i,25}; }

void draw_glyphs(scene& s, const fixture& font, int n)
{
    for (int i = 0; i < n; ++i)
        s.text(font,"A",sizes[i],origin(i).x,origin(i).y,solid,&white);
}

void glyph_pixels(const frame& pixels, const char* label, int n)
{
    for (int i = 0; i < static_cast<int>(sizes.size()); ++i) {
        const glm::ivec2 q(a_point(origin(i),sizes[i],sizes[i]));
        pixel(pixels,label,q.x,q.y,i < n ? 0xffffffffu : 0u,2);
    }
}

void check_consumers(comparison& c, vg_fbo_t& a, vg_fbo_t& b)
{
    const int start_failures = failures;
    const fixture font;
    if (!check(font.valid(),"atlas consumer fixture","load the fixed O1 A")) return;
    font.cache->image_cache.resize(sheet,sheet);
    const auto first = [&](scene& s) { draw_glyphs(s,font,1); };
    const auto second = [&](scene& s) { draw_glyphs(s,font,2); };
    const auto third = [&](scene& s) { draw_glyphs(s,font,3); };
    frame pixels;
    counts uploads{};
    constexpr auto cold_a = "renderer A starts cold";
    constexpr auto cold_b = "renderer B starts cold despite A submitting the same version";
    if (!c.paired(cold_a,a,first,pixels,uploads,1) || !copied(cold_a,uploads,1,0,sheet_bytes)) return;
    glyph_pixels(pixels,cold_a,1);
    if (!c.paired(cold_b,b,first,pixels,uploads,0) || !copied(cold_b,uploads,1,0,sheet_bytes)) return;
    glyph_pixels(pixels,cold_b,1);
    const auto page = tracked_page(font,cold_a);
    if (!page.changes) return;
    const auto v0 = page.changes->revision();

    constexpr auto first_write = "renderer B submits the first new glyph";
    if (!c.paired(first_write,b,second,pixels,uploads,1)) return;
    const auto v1 = page.changes->revision();
    const auto first_bytes = dirty_bytes(page,v0);
    if (!check(v1 == v0+1,first_write,"one new glyph write") ||
        !partial(first_write,uploads,first_bytes)) return;
    glyph_pixels(pixels,first_write,2);

    constexpr auto merged = "lagging renderer A copies both writes as one rectangle";
    if (!c.paired(merged,a,third,pixels,uploads,1)) return;
    const auto both = dirty_bytes(page,v0), newest = dirty_bytes(page,v1);
    if (!check(page.changes->revision() == v1+1 && newest > 0 && both > newest && both > first_bytes,
        merged,"the union is larger than either individual glyph write") ||
        !partial(merged,uploads,both)) return;
    glyph_pixels(pixels,merged,3);

    constexpr auto catchup = "renderer B copies only the most recent write";
    if (!c.paired(catchup,b,third,pixels,uploads,0) || !partial(catchup,uploads,newest)) return;
    glyph_pixels(pixels,catchup,3);
    for (auto* target : {&a,&b}) {
        constexpr auto hot = "both renderer versions now skip unchanged atlas copies";
        if (!c.paired(hot,*target,third,pixels,uploads,0) || !copied(hot,uploads,0,0,0)) return;
        glyph_pixels(pixels,hot,3);
    }
    if (failures == start_failures)
        std::printf("%s atlas consumer upload bytes: cold=%zu first=%zu lagging=%zu newest=%zu hot=0\n",
            backend,sheet_bytes,first_bytes,both,newest);
}

void check_pages(comparison& c, vg_fbo_t& target)
{
    constexpr int page_w = 70, page_h = 80;
    constexpr size_t bytes = size_t(page_w)*page_h*4;
    auto font = std::make_unique<fixture>();
    if (!check(font->valid(),"multipage fixture","load the fixed O1 A")) return;
    font->cache->image_cache.resize(page_w,page_h);
    const auto draw_a = [&](scene& s) { s.text(*font,"A",64,24,25,solid,&white); };
    const auto draw_b = [&](scene& s) { s.text(*font,"A",68,120,25,solid,&white); };
    const auto pair = [&](scene& s) { draw_a(s); draw_b(s); };
    frame pixels, packed;
    counts uploads{};
    constexpr auto first = "multipage sequence starts with one cold page";
    constexpr auto second = "adding a cold page does not upload the hot page";
    if (!c.paired(first,target,draw_a,pixels,uploads,1,bytes) || !copied(first,uploads,1,0,bytes) ||
        !c.paired(second,target,pair,packed,uploads,1,bytes) || !copied(second,uploads,1,0,bytes)) return;
    pixel(pixels,first,56,73,0xffffffffu,2);
    pixel(pixels,first,154,76,0);
    pixel(packed,second,56,73,0xffffffffu,2);
    pixel(packed,second,154,76,0xffffffffu,2);
    const auto& old_cache = font->cache->image_cache;
    if (!check(old_cache._data.size() == 2,second,"the two visible glyphs occupy separate pages")) return;
    const auto old_page = ovg::retain_atlas_page(old_cache,old_cache._data.front());
    if (!check(old_page.image && old_page.changes,second,"retain the first page's version")) return;
    const auto old_rev = old_page.changes->revision();

    constexpr auto hot = "both pages remain hot";
    if (!c.paired(hot,target,pair,pixels,uploads,0,bytes) || !copied(hot,uploads,0,0,0)) return;
    patch_equal(pixels,packed,hot,0,0,width,height);

    constexpr auto rebuilt = "rebuilt source cache is cold at the same page sizes and versions";
    font = std::make_unique<fixture>();
    if (!check(font->valid(),rebuilt,"reload the font in a new cache")) return;
    font->cache->image_cache.resize(page_w,page_h);
    // Reverse the packing order without changing the resulting image.
    const auto repack = [&](scene& s) { draw_b(s); draw_a(s); };
    if (!c.paired(rebuilt,target,repack,pixels,uploads,2,bytes) || !copied(rebuilt,uploads,2,0,2*bytes)) return;
    const auto& new_cache = font->cache->image_cache;
    if (!check(new_cache._data.size() == 2,rebuilt,"still draws from two pages")) return;
    for (auto* image : new_cache._data) {
        const auto page = ovg::retain_atlas_page(new_cache,image);
        check(page.image && page.image != old_page.image && page.changes && page.changes->revision() == old_rev,
            rebuilt,"same revision on an independent page owner");
    }
    patch_equal(pixels,packed,rebuilt,0,0,width,height);
}

void check_dirty_batch(comparison& c, vg_fbo_t& target)
{
    const fixture left, right;
    constexpr auto label = "two warm pages upload distinct dirty rectangles in one frame";
    if (!check(left.valid() && right.valid(),label,"load two independent atlas owners")) return;
    left.cache->image_cache.resize(sheet,sheet);
    right.cache->image_cache.resize(sheet,sheet);
    const auto warm = [&](scene& s) {
        s.text(left,"A",32,24,25,solid,&white);
        s.text(right,"A",44,216,25,solid,&white);
    };
    frame pixels;
    counts uploads{};
    if (!c.paired(label,target,warm,pixels,uploads,2) || !copied(label,uploads,2,0,2*sheet_bytes)) return;
    const auto a = tracked_page(left,label), b = tracked_page(right,label);
    if (!check(a.changes && b.changes && a.image != b.image,label,"the two pages have separate storage")) return;
    const auto av = a.changes->revision(), bv = b.changes->revision();
    if (!c.paired(label,target,[&](scene& s) {
        warm(s);
        s.text(left,"A",44,120,25,solid,&white);
        s.text(right,"A",56,312,25,solid,&white);
    },pixels,uploads,2)) return;
    const auto one = dirty_bytes(a,av), two = dirty_bytes(b,bv);
    if (!check(one > 0 && two > 0 && one != two && one < sheet_bytes && two < sheet_bytes,
        label,"two different source row layouts exercise the batched offsets") ||
        !copied(label,uploads,0,2,one+two)) return;
    for (const auto point : {a_point({24,25},32,32),a_point({120,25},44,44),
        a_point({216,25},44,44),a_point({312,25},56,56)})
        pixel(pixels,label,int(point.x),int(point.y),0xffffffffu,2);
}

bool check_cancelled_texel(probe& p, const counts& cancelled, const ovg::atlas_page_ref& page, uint64_t committed,
    const std::vector<uint32_t>& before, const char* label)
{
    const auto rect = page.changes->region_since(committed,page.changes->revision());
    if (!check(cancelled.first_partial_texture && rect,label,"borrow the resident atlas targeted by the cancelled copy"))
        return false;
    glm::ivec2 changed{-1,-1};
    const int row = page.image->stride/4;
    for (int y = rect->y; y < rect->y + rect->h && changed.x < 0; ++y) {
        for (int x = rect->x; x < rect->x + rect->w; ++x) {
            const auto index = size_t(y)*row + x;
            if (before[index] == 0 && (page.image->data[index] >> 24) > 0) {
                changed = {x,y};
                break;
            }
        }
    }
    if (!check(changed.x >= 0,label,"the cancelled glyph wrote ink over a transparent source texel")) return false;

    // Bypass the renderer so no retry can silently update the texture before the readback.
    SDL_GPUTransferBufferCreateInfo info{};
    info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    info.size = 4;
    auto release = [&](SDL_GPUTransferBuffer* buffer) { SDL_ReleaseGPUTransferBuffer(p.gpu,buffer); };
    const std::unique_ptr<SDL_GPUTransferBuffer,decltype(release)> transfer(SDL_CreateGPUTransferBuffer(p.gpu,&info),release);
    if (!transfer) return check(false,label,SDL_GetError());
    auto* cmd = SDL_AcquireGPUCommandBuffer(p.gpu);
    if (!cmd) return check(false,label,SDL_GetError());
    auto* copy = SDL_BeginGPUCopyPass(cmd);
    if (!copy) {
        SDL_CancelGPUCommandBuffer(cmd);
        return check(false,label,"begin raw atlas download copy pass");
    }
    SDL_GPUTextureRegion source{};
    source.texture = cancelled.first_partial_texture;
    source.x = changed.x;
    source.y = changed.y;
    source.w = source.h = source.d = 1;
    SDL_GPUTextureTransferInfo dest{};
    dest.transfer_buffer = transfer.get();
    SDL_DownloadFromGPUTexture(copy,&source,&dest);
    SDL_EndGPUCopyPass(copy);
    auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) return check(false,label,SDL_GetError());
    const bool ok = SDL_WaitForGPUFences(p.gpu,true,&fence,1);
    SDL_ReleaseGPUFence(p.gpu,fence);
    if (!check(ok,label,"wait for the raw atlas download fence")) return false;
    auto* mapped = static_cast<const uint8_t*>(SDL_MapGPUTransferBuffer(p.gpu,transfer.get(),false));
    if (!mapped) return check(false,label,SDL_GetError());
    const bool transparent = !(mapped[0] | mapped[1] | mapped[2] | mapped[3]);
    SDL_UnmapGPUTransferBuffer(p.gpu,transfer.get());
    return check(transparent,label,"the GPU texel is still transparent after cancellation");
}

void check_cancellation_and_barriers(comparison& c, vg_fbo_t& target)
{
    const fixture font;
    constexpr auto cancel = "cancel after encoding an actual partial copy";
    if (!check(font.valid(),cancel,"load the fixed O1 A")) return;
    auto& cache = font.cache->image_cache;
    cache.resize(sheet,sheet);
    const auto first = [&](scene& s) { draw_glyphs(s,font,1); };
    const auto second = [&](scene& s) {
        s.rect(4,4,10,10,0xffffffffu);
        draw_glyphs(s,font,2);
    };
    const auto retry_draw = [&](scene& s) {
        second(s);
        s.text(font,"A",sizes[2],origin(2).x,origin(2).y,solid,&white);
    };
    const auto fourth = [&](scene& s) { draw_glyphs(s,font,4); };
    frame before, pixels;
    counts uploads{};
    if (!c.paired(cancel,target,first,before,uploads,1) || !copied(cancel,uploads,1,0,sheet_bytes)) return;
    glyph_pixels(before,cancel,1);
    const auto page = tracked_page(font,cancel);
    if (!page.changes) return;
    const auto committed = page.changes->revision();
    const std::vector<uint32_t> atlas_before(page.image->data,
        page.image->data + size_t(page.image->stride/4)*page.image->height);
    counts cancelled{};
    const ovg_text_atlas_test_options options{.uploads=&cancelled,.cancel_after_uploads=true};
    if (!check(!submit(c.p,target,second,options),cancel,"command buffer was not submitted")) return;
    const auto cancelled_revision = page.changes->revision();
    if (!check(cancelled_revision == committed+1,cancel,"the source glyph write survives cancellation")) return;
    const auto needed = dirty_bytes(page,committed);
    if (!partial(cancel,cancelled,needed) || !read(c.p,target,pixels,cancel)) return;
    patch_equal(pixels,before,cancel,0,0,width,height);
    if (!check_cancelled_texel(c.p,cancelled,page,committed,atlas_before,cancel)) return;

    constexpr auto retry = "retry merges the cancelled write with a second new glyph";
    if (!c.paired(retry,target,retry_draw,pixels,uploads,1)) return;
    const auto both = dirty_bytes(page,committed), newest_on_retry = dirty_bytes(page,cancelled_revision);
    if (!check(page.changes->revision() == cancelled_revision+1 && newest_on_retry > 0 &&
        both > needed && both > newest_on_retry,retry,"retry spans both writes since the last successful submission") ||
        !partial(retry,uploads,both)) return;
    glyph_pixels(pixels,retry,3);
    pixel(pixels,retry,8,8,0xffffffffu);
    constexpr auto retry_hot = "only the successful retry makes the page warm";
    if (!c.paired(retry_hot,target,retry_draw,pixels,uploads,0) || !copied(retry_hot,uploads,0,0,0)) return;
    glyph_pixels(pixels,retry_hot,3);

    constexpr auto overflow = "journal eviction forces a full upload";
    const auto lagging = page.changes->revision();
    for (size_t i = 0; i < ovg::atlas_page_changes::capacity; ++i) cache.fill_color(1,1,0xff123456u);
    if (!c.paired(overflow,target,fourth,pixels,uploads,1) || !copied(overflow,uploads,1,0,sheet_bytes)) return;
    const auto current = page.changes->revision();
    if (!check(cache._data.size() == 1 && current == lagging + ovg::atlas_page_changes::capacity + 1 &&
        !page.changes->region_since(lagging,current),overflow,"the real glyph write evicted the oldest needed entry")) return;
    glyph_pixels(pixels,overflow,4);

    constexpr auto alias = "writable alias forces full uploads even at the same revision";
    const auto newest = page.changes->region_since(current-1,current);
    glm::ivec2 pos{};
    auto* writable = cache.push_cache_size({2,2},&pos);
    if (!check(newest && writable == page.image.get() && page.changes->has_writable_alias(),alias,
        "obtain a raw alias to the page with the newest glyph")) return;
    if (!c.paired(alias,target,fourth,pixels,uploads,1) || !copied(alias,uploads,1,0,sheet_bytes)) return;
    glyph_pixels(pixels,alias,4);
    const auto aliased = page.changes->revision();
    // Erase the entire fourth mask through the exposed pointer, without a new version.
    for (int y = newest->y; y < newest->y + newest->h; ++y)
        std::fill_n(writable->data + y*(writable->stride/4) + newest->x,newest->w,0u);
    if (!c.paired(alias,target,fourth,pixels,uploads,1) || !copied(alias,uploads,1,0,sheet_bytes)) return;
    check(page.changes->revision() == aliased,alias,"the edit did not advance the source revision");
    glyph_pixels(pixels,alias,3);
}

void check_queued(comparison& c)
{
    constexpr auto label = "three distinct FBOs submitted without a client wait";
    const fixture live, control;
    if (!check(live.valid() && control.valid(),label,"load independent sources for queued and serial draws")) return;
    live.cache->image_cache.resize(sheet,sheet);
    control.cache->image_cache.resize(sheet,sheet);
    std::array<offscreen,3> targets{offscreen(c.p.renderer),offscreen(c.p.renderer),offscreen(c.p.renderer)};
    std::array<SDL_GPUTexture*,3> textures{};
    for (size_t i = 0; i < targets.size(); ++i) {
        textures[i] = color_texture(&targets[i].fbo);
        if (!check(textures[i] && std::find(textures.begin(),textures.begin()+i,textures[i]) == textures.begin()+i,
            label,"offscreen targets have distinct color textures")) return;
    }
    constexpr std::array markers{0xff0000ffu,0xff00ff00u,0xffff0000u};
    const auto draw = [&](scene& s, const fixture& font, int i) {
        s.rect(4,4,10,10,markers[i]);
        draw_glyphs(s,font,i+1);
    };
    ovg::atlas_page_ref page;
    uint64_t prior{};
    unsigned overlapped{};
    // Queue real GPU work ahead of the small text targets so a fast device
    // has a chance to exercise overlapping submissions even in a short test.
    offscreen backlog(c.p.renderer,2048,1024);
    if (!check(color_texture(&backlog.fbo) && submit(c.p,backlog.fbo,[](scene& s) {
        for (int i = 0; i < 48; ++i)
            s.rect(float(i),0,2000,1024,i % 2 ? 0x80112233u : 0x80332211u);
    },{}),label,"submit preceding GPU work without waiting")) return;
    // Do not call probe::render/resize or read any target in this loop.
    for (int i = 0; i < static_cast<int>(targets.size()); ++i) {
        counts uploads{};
        const ovg_text_atlas_test_options options{.uploads=&uploads};
        if (!check(submit(c.p,targets[i].fbo,[&](scene& s) { draw(s,live,i); },options),label,SDL_GetError())) return;
        if (!i) {
            page = tracked_page(live,label);
            if (!page.changes || !copied(label,uploads,1,0,sheet_bytes)) return;
        } else {
            if (!partial(label,uploads,dirty_bytes(page,prior))) return;
            if (uploads.previous_frame_in_flight) ++overlapped;
        }
        prior = page.changes->revision();
    }
    // Some GPUs may complete each submission before the next upload is encoded.
    std::printf("%s queued atlas: previous frame still in flight during %u/%zu partial submissions\n",
        backend,overlapped,targets.size()-1);
    std::array<frame,3> pixels;
    for (size_t i = 0; i < targets.size(); ++i)
        if (!read(c.p,targets[i].fbo,pixels[i],label)) return;
    for (int i = 0; i < static_cast<int>(targets.size()); ++i) {
        frame full;
        if (!c.full(label,[&](scene& s) { draw(s,control,i); },full,1)) return;
        patch_equal(pixels[i],full,label,0,0,width,height);
        pixel(pixels[i],label,8,8,markers[i]);
        glyph_pixels(pixels[i],label,i+1);
    }
}

void check_raster_routes(probe& p)
{
    const fixture legacy, scoped;
    constexpr auto label = "ordinary raster respects the selected image callback route";
    if (!check(legacy.valid() && scoped.valid(),label,"load separate legacy and scoped fixtures")) return;
    struct restore_callback {
        ovg_ctx_cb* cb;
        decltype(ovg_ctx_cb::image_update) original;
        ~restore_callback() { cb->image_update = original; }
    } restore{p.cb,p.cb->image_update};
    const auto legacy_callback = [](rvg_t* vg, vg_image_t* page, vg_image_desc_t* desc) {
        auto copy = *desc;
        if (copy.idx == ovg_scoped_atlas_tag) copy.idx = 0;
        ovg_image_update(vg,page,&copy);
    };
    p.cb->image_update = legacy_callback;
    counts uploads{};
    frame before, after;
    const ovg_text_atlas_test_options options{.uploads=&uploads};
    if (!check(submit(p,p.fbo,[&](scene& s) { s.text(legacy,"A",32,24,25); },options),label,SDL_GetError()) ||
        !copied(label,uploads,0,0,0) || !read(p,p.fbo,before,label)) return;
    const auto q = a_point({24,25},32,32);
    pixel(before,label,int(q.x),int(q.y),solid,2);

    p.cb->image_update = restore.original;
    bool dropped = false;
    const auto submitted = submit(p,p.fbo,[&](scene& s) {
        s.text(scoped,"A",44,120,25); // Ordinary geometry selects the real scoped binding.
        if (scoped.cache->image_cache._data.empty()) return;
        auto* page = scoped.cache->image_cache._data.front();
        vg_image_desc_t replacement{};
        replacement.width = page->width;
        replacement.height = page->height;
        replacement.stride = page->stride;
        replacement.format = VG_FORMAT_BGRA8;
        replacement.pixels = page->data;
        s.cb->image_update(s.vg,page,&replacement); // Remove the scoped descriptor after encoding.
        dropped = true;
    },options);
    if (check(dropped && !submitted && std::string(SDL_GetError()).find("coverage atlas") != std::string::npos,
        label,"missing actual scoped geometry dependency cancels before legacy uploads") && read(p,p.fbo,after,label))
        patch_equal(after,before,label,0,0,width,height);

    p.cb->image_update = legacy_callback;
    dropped = false;
    const auto replaced = submit(p,p.fbo,[&](scene& s) {
        s.text(legacy,"A",32,120,25);
        if (legacy.cache->image_cache._data.empty()) return;
        auto* page = legacy.cache->image_cache._data.front();
        vg_image_desc_t broken{};
        broken.width = page->width;
        broken.height = page->height;
        broken.stride = page->stride;
        broken.format = VG_FORMAT_BGRA8;
        broken.idx = ovg_scoped_atlas_tag; // Actual geometry would now bind a pending scoped page.
        restore.original(s.vg,page,&broken);
        dropped = true;
    },options);
    if (check(dropped && !replaced && std::string(SDL_GetError()).find("coverage atlas") != std::string::npos,
        label,"late scoped replacement with no pixels cannot submit missing glyphs") && read(p,p.fbo,after,label))
        patch_equal(after,before,label,0,0,width,height);
}

void check_copies_only(comparison& c)
{
    const fixture font;
    constexpr auto label = "real fenced atlas copy commits even without starting a render pass";
    if (!check(font.valid(),label,"load atlas fixture")) return;
    font.cache->image_cache.resize(sheet,sheet);
    const auto warm = [&](scene& s) { draw_glyphs(s,font,1); };
    const auto next = [&](scene& s) { draw_glyphs(s,font,2); };
    frame original, after, pixels;
    counts copies{};
    if (!c.paired(label,c.p.fbo,warm,original,copies,1)) return;
    const auto page = tracked_page(font,label);
    if (!page.changes) return;
    const auto prior = page.changes->revision();
    const ovg_text_atlas_test_options options{.uploads=&copies,.submit_copies_only=true};
    if (!check(!submit(c.p,c.p.fbo,next,options),label,"no render pass reports no completed frame") ||
        !partial(label,copies,dirty_bytes(page,prior)) || !read(c.p,c.p.fbo,after,label)) return;
    patch_equal(after,original,label,0,0,width,height);
    if (c.paired(label,c.p.fbo,next,pixels,copies,1) && copied(label,copies,0,0,0))
        glyph_pixels(pixels,label,2);
}

void check_device_quarantine(probe& p, vg_fbo_t& other)
{
    const fixture font;
    constexpr auto label = "fatal scoped error rejects other contexts on the device wrapper";
    if (!check(font.valid(),label,"load atlas fixture")) return;
    font.cache->image_cache.resize(sheet,sheet);
    counts copies{};
    if (!check(submit(p,p.fbo,[&](scene& s) { draw_glyphs(s,font,1); },{}),label,SDL_GetError())) return;
#ifdef TEST_VGUI_SDL3
    if (!check(vgpu_acquire_swapchain(other.ctx,&other,1,false) == 1 &&
        vgpu_current_command_buffer(other.ctx),label,"another context already owns a command buffer")) return;
#endif
    const ovg_text_atlas_test_options options{.uploads=&copies,.cancel_after_uploads=true,.simulate_failed_cancel=true};
    const auto rebuild_error = [] { return std::string(SDL_GetError()).find("recreate the GPU device") != std::string::npos; };
    if (!check(!submit(p,p.fbo,[&](scene& s) { draw_glyphs(s,font,2); },options) &&
        copies.partial_copies == 1 && rebuild_error(),label,"cancel safely, then inject a fatal result after encoding")) return;
    bool called = false;
    SDL_ClearError();
    check(!submit(p,other,[&](scene&) { called = true; },{}) && !called && rebuild_error(),
        label,"another context refuses rendering before callback");
    SDL_ClearError();
#ifdef TEST_VGUI_SDL3
    check(!vgpu_current_command_buffer(other.ctx) && rebuild_error(),
        label,"another context cannot expose its earlier command buffer");
    SDL_ClearError();
    check(vgpu_acquire_swapchain(other.ctx,&other,1,false) == 0 && rebuild_error(),
        label,"another context refuses to acquire");
    SDL_ClearError();
    vgpu_blit_texture(other.ctx,color_texture(&other),width,height,color_texture(&p.fbo),width,height);
    check(rebuild_error() && copies.quarantined_staging_slots == 1,
        label,"blit is also refused and the upload slot was isolated from reuse");
#else
    check(ovg_get_window_swapchain(other.ctx,&other,1,false) == 0 && rebuild_error(),
        label,"another context refuses to acquire");
    SDL_ClearError();
    auto* cmd = ovg_get_command_buffer(other.ctx);
    check(!cmd && rebuild_error(),label,"independent command buffer acquisition is also refused");
    if (cmd) SDL_CancelGPUCommandBuffer(cmd);
#endif
}

} // namespace atlas_partial_test

void check_atlas_partial_upload(probe& p)
{
    using namespace atlas_partial_test;
    constexpr auto label = "partial atlas upload test targets";
    if (!check(p.resize(width,height),label,SDL_GetError())) return;
#ifdef TEST_VGUI_SDL3
    const std::unique_ptr<renderer_t,decltype(&vgpu_destroy_context)> b(
        vgpu_create_context(p.device,format,SDL_GPU_TEXTUREFORMAT_INVALID,SDL_GPU_SAMPLECOUNT_1),vgpu_destroy_context),
        control(vgpu_create_context(p.device,format,SDL_GPU_TEXTUREFORMAT_INVALID,SDL_GPU_SAMPLECOUNT_1),vgpu_destroy_context);
#else
    const std::unique_ptr<renderer_t,decltype(&free_ovgctx_sdl3)> b(
        new_ovgctx_sdl3(p.device,format,p.depth,SDL_GPU_SAMPLECOUNT_1),free_ovgctx_sdl3),
        control(new_ovgctx_sdl3(p.device,format,p.depth,SDL_GPU_SAMPLECOUNT_1),free_ovgctx_sdl3);
#endif
    if (!check(b && control,label,"create independent renderer B and full-upload control")) return;
    offscreen secondary(b.get()), reference(control.get());
    if (!check(color_texture(&secondary.fbo) && color_texture(&reference.fbo),label,SDL_GetError())) return;
    comparison c{p,reference.fbo};
    check_consumers(c,p.fbo,secondary.fbo);
    check_pages(c,p.fbo);
    check_dirty_batch(c,p.fbo);
    check_cancellation_and_barriers(c,p.fbo);
    check_queued(c);
    check_raster_routes(p);
    check_copies_only(c);
    check_device_quarantine(p,secondary.fbo); // Last: the wrapper may not be used after fatal.
}
