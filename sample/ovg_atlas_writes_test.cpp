// Headless validation of the production font-atlas writer, not the GPU uploader.
#include <glm/glm.hpp>
#include "ovg.h"
#include "ovg_fonts.h"
#include "ovg_atlas_writes.h"
#include <hb.h>
#include <hb-raster.h>

#include <cstdio>
#include <vector>

namespace {
using ovg::atlas_page_ref;
using ovg::atlas_write_rect;
using rect_result = std::optional<atlas_write_rect>;

int failures{};
bool check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
    return ok;
}

bool equals(rect_result r, atlas_write_rect expected) {
    return r && r->x == expected.x && r->y == expected.y && r->w == expected.w && r->h == expected.h;
}

uint64_t revision(const atlas_page_ref& page) { return page.changes->revision(); }
rect_result since(const atlas_page_ref& page, uint64_t from) {
    return page.changes->region_since(from, revision(page));
}

struct fixture {
    std::unique_ptr<font_cache_cx, decltype(&free_font_cache)> cache{new_font_cache(), free_font_cache};
    std::unique_ptr<font_familys_t, decltype(&delete_font_family)> fonts{nullptr, delete_font_family};
    bool load(const char* file) {
        if (!cache || !load_font_from_path(cache.get(), file, "AtlasFixture")) return false;
        fonts.reset(new_font_family(cache.get(), "AtlasFixture", nullptr));
        return fonts && fonts->count == 1;
    }
    atlas_page_ref draw(const char* str, int ppem, int min_subpixel = 0, glm::ivec4* uv = nullptr) {
        text_st_t text{};
        text.text = str;
        text.text_len = -1;
        text_style_t style{};
        style.family = fonts.get();
        style.fontsize = float(ppem);
        style.min_subpixel = min_subpixel;
        vg_text_run_cx run;
        text_draw_list list;
        if (!new_text_run(&run, &text, &style, nullptr)) return {};
        run.populate_draw_list(list, 0, ppem, 0xffffffffu, vg_text_run_cx::COLOR_BODY);
        if (list.cmds.size() != 1 || list.cmds[0].type != glyph_draw_cmd::RASTER) return {};
        if (uv) *uv = list.cmds[0].entry->uv_rect;
        return ovg::retain_glyph_atlas_page(*list.cmds[0].entry);
    }
};

std::size_t pixel_count(const ovg_image_data& img) { return std::size_t(img.width) * img.height; }
struct observation {
    image_cache_cx& cache;
    rect_result rect;
    uint64_t version{};
    unsigned calls{};
    bool copied{};
    static void report(void* user, ovg_image_data* page, int x, int y, int w, int h) noexcept {
        auto& o = *static_cast<observation*>(user);
        o.rect = atlas_write_rect{x, y, w, h};
        ++o.calls;
        const auto ref = ovg::retain_atlas_page(o.cache, page);
        o.version = ref.changes ? revision(ref) : 0;
        o.copied = false;
        for (int row = y; row < y+h; ++row)
            for (int col = x; col < x+w; ++col)
                o.copied |= page->data[row * page->width + col] != 0;
    }
};

bool reproduces_write(const ovg_image_data& img, const std::vector<uint32_t>& before, rect_result rect) {
    if (!rect || rect->x < 0 || rect->y < 0 || rect->w <= 0 || rect->h <= 0 ||
        rect->x + rect->w > img.width || rect->y + rect->h > img.height) return false;
    auto restored = before;
    for (int y = rect->y; y < rect->y + rect->h; ++y) {
        const auto offset = y*img.width + rect->x;
        std::copy_n(img.data+offset, rect->w, restored.data()+offset);
    }
    return restored != before && std::equal(restored.begin(), restored.end(), img.data);
}

void test_glyph_writes() {
    fixture f;
    if (!check(f.load(VGUI_SOURCE_DIR "/sample/res/fonts/ovg-color-glyph-fixture/OvgColorGlyphFixture.ttf"),
        "load the fixed grayscale + COLRv0 font")) return;
    auto& cache = f.cache->image_cache;
    cache.resize(192,192);
    cache.fill_color(2,2,0xff332211);
    if (!check(cache._data.size() == 1, "fill opens one page")) return;
    const auto page = ovg::retain_atlas_page(cache, cache._data.front());
    if (!check(page.image && page.changes, "retain the page and change history")) return;
    const auto lagging = revision(page);
    const auto snapshot = [&] {
        return std::vector<uint32_t>(page.image->data, page.image->data + pixel_count(*page.image));
    };
    const auto before = snapshot();
    observation o{cache};
    const ovg::scoped_atlas_writes observe(observation::report, &o);
    glm::ivec4 gray_uv{};
    page.image->valid = false; // Simulate legacy consumption of the preceding fill.
    const auto a = f.draw("A", 100, 0, &gray_uv);
    if (!check(a.image == page.image && o.calls == 1 && o.rect && o.copied &&
        o.version == lagging+1 && revision(page) == o.version && page.image->valid,
        "gray glyph writes and publishes revision before the experiment callback")) return;
    const auto gray = since(page, lagging);
    // The fixture's A spans X=100..900, Y=0..700 at 1000 UPEM. At 100 ppem
    // the actual bitmap is exactly 80 by 70; the reserved gutter is not written.
    check(equals(gray,{gray_uv.x,gray_uv.y,80,70}) && equals(gray,*o.rect) &&
        reproduces_write(*page.image,before,gray), "gray dirty rectangle reconstructs the independently observed page bytes");
    const auto current = revision(page);
    const auto after_gray = snapshot();
    page.image->valid = false;
    const auto emoji = f.draw("\xf0\x9f\x98\x83", 32);
    if (!check(emoji.image == page.image && o.calls == 2 && o.rect && o.copied &&
        o.version == current+1 && revision(page) == o.version && page.image->valid,
        "COLRv0 writes on the same page")) return;
    const auto color = since(page,current);
    check(equals(color,*o.rect) && reproduces_write(*page.image,after_gray,color),
        "fast consumer sees only the BGRA write");
    const auto both = since(page,lagging);
    check(both && both->w*both->h > o.rect->w*o.rect->h &&
        reproduces_write(*page.image,before,both) && equals(since(page,lagging),*both),
        "lagging consumer sees the union; querying does not consume the history");
    page.image->valid = false;
    f.draw("A",100);
    check(o.calls == 2 && revision(page) == current+1 && !page.image->valid,
        "cache hit does not rewrite or bump the page");
    check(!since(page,0) && !since(page,revision(page)) &&
        !page.changes->region_since(lagging,current), "cold, unchanged and stale target do not produce a rectangle");
}

void test_lcd_and_pages() {
    fixture f;
    if (!check(f.load(VGUI_SOURCE_DIR "/sample/res/fonts/DejaVuSans.ttf"), "load DejaVu fixture")) return;
    auto& cache = f.cache->image_cache;
    cache.resize(180,140);
    const auto page = f.draw("A",24);
    if (!check(page.changes != nullptr, "normal A8 glyph has a journal")) return;
    const auto before = revision(page);
    const std::vector<uint32_t> old_pixels(page.image->data,page.image->data+pixel_count(*page.image));
    page.image->valid = false;
    const auto lcd = f.draw("A",24,32);
    if (!check(lcd.image == page.image && f.cache->_sub_glyph_cache.size() == 1 &&
        page.image->valid && !std::equal(old_pixels.begin(),old_pixels.end(),page.image->data) &&
        revision(page) == before+1 && !since(page,before), "real LCD write advances version as a full-upload barrier")) return;
    const auto lcd_version = revision(page);
    const auto gray = f.draw("B",24);
    check(gray.image == page.image && revision(page) == lcd_version+1 &&
        since(page,lcd_version) && !since(page,before), "partial query resumes after a consumer crosses the LCD barrier");

    fixture two;
    if (!check(two.load(VGUI_SOURCE_DIR "/sample/res/fonts/DejaVuSans.ttf"), "load multi-page fixture")) return;
    two.cache->image_cache.resize(70,80);
    auto old = two.draw("A",64);
    if (!check(old.image != nullptr, "first page of a two-page cache")) return;
    const auto old_revision = revision(old);
    const auto next = two.draw("B",64);
    if (!check(next.image && next.image != old.image, "second packed glyph requires a separate page")) return;
    check(revision(old) == old_revision && revision(next) == old_revision,
        "failed fit on the first page does not advance it; equal revisions belong to independent owners");
    std::weak_ptr<ovg_image_data> old_owner = old.image;
    two.cache->clear_load();
    check(!old_owner.expired() && revision(old) == old_revision && since(old,old_revision-1),
        "retained page keeps its journal alive after font cache reset");
    if (check(two.load(VGUI_SOURCE_DIR "/sample/res/fonts/DejaVuSans.ttf"), "rebuild the font after reset")) {
        const auto rebuilt = two.draw("A",64);
        check(rebuilt.image && (old_owner.owner_before(rebuilt.image) || rebuilt.image.owner_before(old_owner)),
            "rebuilt page can never be matched by old revision alone");
    }
    old = {};
    check(old_owner.expired(), "journal does not own a page or leak past last reader");
}

void test_history_and_untracked() {
    image_cache_cx cache;
    cache.fill_color(1,1,0xffffffff);
    if (!check(cache._data.size() == 1, "start a single tracked fill page")) return;
    const auto page = ovg::retain_atlas_page(cache,cache._data.front());
    const auto committed = revision(page);
    for (unsigned n = 0; n < ovg::atlas_page_changes::capacity; ++n) cache.fill_color(1,1,0xff665544);
    check(revision(page) == committed+128 && since(page,committed), "all 128 retained writes are queryable");
    const auto latest = revision(page);
    page.image->valid = false;
    const auto last_pos = cache.fill_color(2,2,0xff336699);
    check(!since(page,committed) && since(page,committed+1) &&
        equals(since(page,latest),{last_pos.x,last_pos.y,2,2}) && page.image->valid &&
        page.image->data[(last_pos.y+1)*page.image->width+last_pos.x+1] == 0xff336699,
        "129 writes force only the oldest consumer to use full upload");

    const auto before_raw = revision(page);
    glm::ivec2 raw{};
    page.image->valid = false;
    if (check(cache.push_cache_size({2,2},&raw) == page.image.get(), "obtain a writable raw alias")) {
        const auto alias_version = revision(page);
        check(page.image->valid,"writable alias still marks the legacy atlas dirty");
        cache.fill_color(1,1,0xffaabbcc);
        check(alias_version == before_raw+1 && page.changes->has_writable_alias() &&
            !since(page,alias_version), "later known writes cannot requalify a page that exposed mutable pixels");
    }
}

void test_hb_bitmap() {
    image_cache_cx cache;
    cache.resize(16,12);
    cache.fill_color(1,1,0xff123456);
    if (!check(!cache._data.empty(), "initialize bitmap test page")) return;
    const auto page = ovg::retain_atlas_page(cache,cache._data.front());
    const auto before = revision(page);
    std::unique_ptr<hb_raster_image_t,decltype(&hb_raster_image_destroy)> pixels(
        hb_raster_image_create_or_fail(),hb_raster_image_destroy);
    if (!check(pixels != nullptr, "initialize pinned HarfBuzz raster image")) return;
    const auto configure = [&](hb_raster_format_t format, unsigned w, unsigned h, unsigned stride) {
        const hb_raster_extents_t ext{0,0,w,h,stride};
        if (!check(hb_raster_image_configure(pixels.get(),format,&ext), "configure synthetic HB source")) return false;
        hb_raster_image_clear(pixels.get());
        return true;
    };
    glm::ivec2 pos{};
    page.image->valid = false;
    if (configure(HB_RASTER_FORMAT_A8,3,2,3)) {
        check(cache.push_cache_bitmap(pixels.get(),&pos) == page.image.get() &&
            revision(page) == before && !page.image->valid, "all-zero A8 skips stores and does not create a new version");
    }
    if (configure(HB_RASTER_FORMAT_BGRA32,3,2,12)) {
        // Test-only sentinel seed, before any consumer exists: make an omitted
        // store distinguishable even though the atlas normally starts at zero.
        std::fill_n(page.image->data,pixel_count(*page.image),0xff112233u);
        const std::vector<uint32_t> seeded(page.image->data,page.image->data+pixel_count(*page.image));
        check(cache.push_cache_bitmap(pixels.get(),&pos) == page.image.get() &&
            revision(page) == before+1 && equals(since(page,before),{pos.x,pos.y,3,2}) &&
            page.image->valid && page.image->data[(pos.y+1)*page.image->width+pos.x+2] == 0 &&
            reproduces_write(*page.image,seeded,since(page,before)),
            "transparent BGRA actually stores pixels and records the unpadded rectangle");
    }
    if (configure(HB_RASTER_FORMAT_A8,24,16,24)) {
        const auto valid = revision(page);
        const auto sentinel = page.image->data[0];
        page.image->valid = false;
        pos = {-1,-1};
        check(!cache.push_cache_bitmap(pixels.get(),&pos) && pos == glm::ivec2(-1,-1) &&
            revision(page) == valid && !page.image->valid && cache._data.size() == 1,
            "bitmap too large fails without committing invalid coordinates or dirtying the existing page");
        check(!cache.push_cache_size({24,16},&pos) && cache._data.size() == 1 && revision(page) == valid,
            "oversized raw reservation creates no page and exposes no writable alias");
        cache.fill_color(24,16,0xffffffff);
        check(revision(page) == valid && page.image->data[0] == sentinel && !page.image->valid,
            "fill too large does not write or publish");
    }
}
} // namespace

int main() {
    test_glyph_writes();
    test_lcd_and_pages();
    test_history_and_untracked();
    test_hb_bitmap();
    std::printf("OVG atlas write journal: %d failure(s)\n",failures);
    return failures ? 1 : 0;
}
