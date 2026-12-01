// Included inside the GPU test's anonymous namespace, after the probe helpers.
namespace colr_fallback {

constexpr int x = 32, y = 28, em = 400;
using result = ovg_colr_result;

void check_mixed(probe& p)
{
    constexpr auto name = "gpu-transparent.ttf: mixed COLR routes";
    const fixture font("gpu-transparent.ttf");
    if (!check(font.valid(),name,"load mixed COLR fixture")) return;
    result route{};
    unsigned layers = 0;
    ovg_colr_test_options opts{};
    opts.exact_font = font.bytes;
    opts.gid = 4; // GID 3 in this non-primary face is not approved for O2.
    opts.pixel_fixture = ovg_colr_pixel_fixture::transparent;
    opts.result = &route;
    opts.collected_layers = &layers;

    // Use one add_text call per frame. As in the O1 ordering test, ICU line
    // breaks reset x; the deliberately short line advance overlaps the ink
    // without changing advance, font metrics, or per-glyph drawing order.
    constexpr float line_advance = 80;
    const auto draw = [&](const char* label, const char* first, const char* second, frame& out) {
        const auto text = std::string(first) + '\n' + second;
        if (!p.render(label,out,[&](scene& s) {
            s.text(font,text.c_str(),em,x,y,0xffffffffu,line_advance,2); // ICU line break
        },true,&opts)) return false;
        check(route == result::published && layers == 1,label,"only the GID 4 gradient takes the O2 route");
        check(font.tile_bytes() > 0,label,"large unapproved GID 3 populated the O1 color tile cache");
        return true;
    };

    constexpr auto vector_last = "mixed run: O2 red gradient over O1 blue";
    frame over_blue;
    if (draw(vector_last,v0,v1,over_blue)) {
        // At the pixel center, v0 sees (601.25,278.75), inside its blue
        // rectangle; v1 sees (557.25,412.75) after removing the (+44,+66)
        // translation, inside the accent and outside the hole. With
        // t=(x-y)/600, premultiplied red over opaque blue is (194,0,61).
        pixel(over_blue,vector_last,x+240,y+288,rgba(194,0,61),3);
    }
    constexpr auto bitmap_last = "mixed run: O1 blue over O2 red gradient";
    frame over_red;
    if (draw(bitmap_last,v1,v0,over_red)) {
        // Same screen pixel: v0 now sees y=478.75 (still blue), and the
        // underlying v1 sees local y=212.75 (still inside its accent).
        pixel(over_red,bitmap_last,x+240,y+288,rgba(0,0,255));
        // Also prove the vector draw survived in this frame: local y=442.75
        // is above v0's red base in screen space. Here 255*(1-t) rounds to 206.
        pixel(over_red,bitmap_last,x+240,y+196,rgba(206,0,0,206),3);
    }
}

bool equal_without_marker(const frame& fallback, const frame& control, const char* label)
{
    if (!check(fallback.width == control.width && fallback.height == control.height &&
        fallback.pixels.size() == control.pixels.size(),label,"same readback extent as pure O1")) return false;
    for (int py = 0; py < control.height; ++py) {
        for (int px = 0; px < control.width; ++px) {
            if (px >= 4 && px < 8 && py >= 4 && py < 8) continue;
            const auto expected = control.at(px,py);
            if (fallback.at(px,py) != expected)
                return pixel(fallback,label,px,py,expected); // Log first differing pixel.
        }
    }
    return true;
}

bool compare_with_o1(probe& p, const fixture& font, const char* label, int size,
    ovg_colr_test_options opts, result expected, unsigned prepared, frame& out)
{
    result actual{};
    unsigned layers = 0;
    opts.result = &actual;
    opts.collected_layers = &layers;
    const auto sentinel = rgba(13,187,211);
    const auto draw = [&](scene& s) {
        // Leave the caller's path and brush live across the rejected glyph.
        s.cb->set_source_color(s.vg,sentinel);
        s.cb->new_path(s.vg);
        s.cb->move_to(s.vg,470,280);
        s.cb->line_to(s.vg,494,280);
        s.text(font,v1,size,x,y);
        s.cb->line_to(s.vg,494,300);
        s.cb->line_to(s.vg,470,300);
        s.cb->close_path(s.vg);
        s.cb->fill(s.vg);
    };
    const auto before = font.tile_bytes();
    if (!p.render(label,out,draw,true,&opts)) return false;
    check(actual == expected && layers == prepared,label,"expected routing result and collected first-layer count");
    const auto after = font.tile_bytes();
    check(after > before,label,"opted-in pass populated its large O1 color tile");
    pixel(out,label,482,290,sentinel);

    frame control;
    const auto control_label = std::string(label) + " (explicit O1)";
    if (p.render(control_label.c_str(),control,draw,false,&opts)) {
        check(actual == result::none && layers == 0,control_label.c_str(),"disabled scope never enters the collector");
        check(font.tile_bytes() == after,control_label.c_str(),"disabled scope reuses the same fallback tile");
        equal_without_marker(out,control,label);
    }
    return true;
}

} // namespace colr_fallback

void check_fallback_pixels(probe& p, fixture& primary)
{
    namespace f = colr_fallback;
    f::check_mixed(p);
    const auto red = rgba(255,0,0), blue = rgba(0,0,255);
    {
        constexpr auto label = "fill_limit=1 after the first of two layers";
        ovg_colr_test_options opts{};
        opts.fill_limit = 1;
        frame out;
        // At 403px the red left edge is x+40.3, not on an integer. The O1
        // tile's first ink texel is partially covered while the vector
        // triangle covers its center. An early red fill can't hide beneath
        // the opaque tile interiors everywhere in the image comparison.
        if (f::compare_with_o1(p,primary,label,403,opts,f::result::limit,1,out)) {
            pixel(out,label,f::x+80,f::y+360,red);
            const auto edge_alpha = out.at(f::x+40,f::y+360) >> 24;
            check(edge_alpha > 0 && edge_alpha < 255,label,"O1 boundary exposes any leaked opaque first layer");
            const auto accent = out.at(f::x+186,f::y+205);
            check((accent >> 24) == 255 && accent != red,label,"the fallback retains the second layer");
        }
    }
    {
        constexpr auto label = "stops33.ttf: reject after the legal red layer";
        const fixture font("stops33.ttf");
        if (check(font.valid(),label,"load 33-stop fixture")) {
            ovg_colr_test_options opts{};
            opts.exact_font = font.bytes;
            opts.gid = 4;
            frame out;
            if (f::compare_with_o1(p,font,label,f::em,opts,f::result::stops,1,out)) {
                pixel(out,label,f::x+80,f::y+360,red);
                // About (421,429) in the untranslated accent; the hole is
                // elsewhere. Don't use O1 interpolation as a color oracle.
                const auto accent = out.at(f::x+168,f::y+228);
                check((accent >> 24) == 255 && accent != red,label,"O1 retains the rejected gradient over red");
            }
        }
    }
    {
        constexpr auto label = "gpu-cff-fallback.otf: CFF stays on O1";
        const fixture font("gpu-cff-fallback.otf");
        if (!check(font.valid(),label,"load CFF fallback fixture")) return;
        auto* face = hb_font_get_face(font.family->familys[0]->font);
        auto* cff = hb_face_reference_table(face,HB_TAG('C','F','F',' '));
        const bool has_cff = hb_blob_get_length(cff) != 0;
        hb_blob_destroy(cff);
        check(has_cff,label,"fixture contains a real OpenType CFF table");
        ovg_colr_test_options opts{};
        opts.exact_font = font.bytes;
        opts.gid = 4; // Exact blob/GID alone must not admit CFF for O2.
        frame out;
        if (f::compare_with_o1(p,font,label,f::em,opts,f::result::none,0,out)) {
            pixel(out,label,f::x+80,f::y+360,red); // (200,100) in the bottom layer.
            pixel(out,label,f::x+200,f::y+260,blue); // (500,350) inside the blue layer.
            // (285,350) is between the cubic's x=270 and its x=300 chord.
            pixel(out,label,f::x+114,f::y+260,blue);
        }
    }
}
