// Included by the dual-backend Vulkan acceptance harness.
namespace text_gradient_state {
constexpr std::array<ovg_text_gradient_stop,2> red_stops{{{0,0xff0000ffu},{1,0xff0000ffu}}};
constexpr std::array<ovg_text_gradient_stop,2> blue_stops{{{0,0xffff0000u},{1,0xffff0000u}}};
constexpr ovg_text_gradient red_brush{{0,0},{1,0},red_stops};
constexpr ovg_text_gradient blue_brush{{0,0},{1,0},blue_stops};
constexpr std::array<ovg_text_gradient_stop,2> duplicate_stops{{{.5f,0xff0000ffu},{.5f,0xffffffffu}}};
constexpr ovg_text_gradient invalid_brush{{0,0},{1,0},duplicate_stops};

void color_and_budget(probe& p, const fixture& font)
{
    constexpr int sz = 100;
    const auto ink = glm::ivec2(a_point({30,36},sz,sz));
    ovg_text_gradient_stats stats{};
    const ovg_text_gradient_test_options observe{.stats=&stats};
    // An otherwise unused variant of the text ensures the first call is cold.
    constexpr auto words = "A AA";
    for (const auto* brush : {&red_brush,&blue_brush}) {
        constexpr auto label = "brush-only update does not shape";
        frame f;
        if (!p.render(label,f,[&](scene& s) { s.text(font,words,sz,30,36,solid,brush,&observe); })) continue;
        check(stats.gradient_glyphs == 3 && stats.fallback_glyphs == 0,label,"three ink glyphs; space is not drawn");
        check(stats.shaped == (brush == &red_brush),label,"cold shape, then a cache hit for the same text");
        pixel(f,label,ink.x,ink.y,brush->stops.front().color);
    }

    // 600-unit A advances, sampled at 500 units in each crossbar.
    // At these positions the adjacent glyph cannot hide the rejected one.
    const auto three = [&](const char* label, const ovg_text_gradient_test_options& opts, bool across_draws,
        size_t accepted, size_t budget, size_t reservation) {
        frame f;
        if (!p.render(label,f,[&](scene& s) {
            if (!across_draws) s.text(font,"AAA",sz,30,36,solid,&red_brush,&opts);
            else for (int i=0;i<3;++i) {
                s.text(font,"A",sz,30.f + i*60,36,solid,&red_brush,&opts);
                check(stats.gradient_glyphs == (i < static_cast<int>(accepted) ? 1u : 0u),label,"frame budget survives across calls");
                check(stats.budget_failures == (i < static_cast<int>(accepted) ? 0u : 1u),label,"precise frame budget rejection");
            }
        })) return;
        if (!across_draws) check(stats.gradient_glyphs == accepted && stats.budget_failures == budget &&
            stats.publication_failures == reservation && stats.fallback_glyphs == budget + reservation,
            label,"route and failure reason match the injection");
        for (int i=0;i<3;++i) pixel(f,label,ink.x + i*60,ink.y,i < static_cast<int>(accepted) ? red_stops[0].color : solid,1);
    };
    three("per-call glyph budget", {.stats=&stats,.glyph_limit=2},false,2,1,0);
    three("frame glyph budget", {.stats=&stats,.frame_glyph_limit=2},true,2,1,0);
    three("glyph vertex budget", {.stats=&stats,.glyph_vertex_limit=3},false,0,3,0);
    three("mesh publication fails before any gradient draw", {.stats=&stats,.fail_publish=true},false,0,0,3);
    three("next frame recovers after transient failure", {.stats=&stats},false,3,0,0);
}

void preserved_path_and_effects(probe& p, const fixture& font)
{
    constexpr int sz = 100;
    const auto ink = glm::ivec2(a_point({30,36},sz,sz));
    const auto shadow_sample = ink + glm::ivec2(145,0);
    const auto brush_color = rgba(19,187,213);
    const auto shadow_color = rgba(0,128,255);
    const auto stroke_color = rgba(219,31,170);
    const auto draw = [&](scene& s, int route, const ovg_text_gradient_test_options& opts) {
        s.clip(12,18,508,380); // Right edge x=520; remains active until after the caller's pending fill.
        s.cb->new_path(s.vg);
        s.cb->set_source_color(s.vg,brush_color);
        s.cb->move_to(s.vg,506,50);
        s.cb->line_to(s.vg,535,50);
        const auto* before_path = s.vg->path;
        const auto* before_state = s.vg->st;
        text_st_t text{};
        text.text = "A";
        text.text_len = -1;
        text.pos = {30,36};
        text_style_t style{};
        style.family = font.family;
        style.fontsize = sz;
        style.color = solid;
        style.stroke = 5;
        style.color_stroke = stroke_color;
        style.shadow_pos = {145,0};
        style.color_shadow = shadow_color;
        text_box_rt box{};
        box.baseline = sz;
        s.draw_text(text,style,box,route == 2 ? &invalid_brush : &red_brush,&opts);
        check(before_path == s.vg->path && before_state == s.vg->st,"pending caller fill","state and path bindings survive the call");
        s.cb->line_to(s.vg,535,75);
        s.cb->line_to(s.vg,506,75);
        s.cb->close_path(s.vg);
        s.cb->fill(s.vg);
        s.unclip();
        s.rect(530,140,20,20,brush_color);
    };
    for (int route=0;route<3;++route) {
        const char* label = route == 0 ? "open path plus stroke, gradient success" :
            route == 1 ? "open path plus stroke, publication failure" : "open path plus stroke, invalid brush";
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options opts{.stats=&stats,.fail_publish=route == 1};
        frame f;
        if (!p.render(label,f,[&](scene& s) { draw(s,route,opts); })) continue;
        check(stats.gradient_glyphs == (route == 0 ? 1u : 0u) &&
            stats.publication_failures == (route == 1 ? 1u : 0u),label,"correct body path for the scenario");
        pixel(f,label,ink.x,ink.y,route == 0 ? red_stops[0].color : solid,1);
        pixel(f,label,shadow_sample.x,shadow_sample.y,shadow_color,1);
        check(std::count(f.pixels.begin(),f.pixels.end(),stroke_color) > 20,label,"positive stroke is still drawn in its own color");
        pixel(f,label,513,61,brush_color);
        pixel(f,label,527,61,0);
        pixel(f,label,540,150,brush_color);
    }
}

void recording(probe& p, const fixture& font)
{
    constexpr int sz = 400; // Solid on both recording paths; no atlas quad to independently refuse recording.
    const auto ink = glm::ivec2(a_point({30,0},sz,sz));
    for (int phase=0;phase<4;++phase) {
        const char* label = phase == 0 ? "target without O3 rejects valid brush recording" :
            phase == 1 ? "temporary failure rejects valid brush recording" :
            phase == 2 ? "recovered gradient is not captured for replay" : "invalid brush retains old recording behavior";
        const bool valid = phase != 3;
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options opts{.stats=&stats,.fail_publish=phase == 1};
        frame f;
        if (!p.render(label,f,[&](scene& s) {
            s.cb->start_recording(s.vg);
            s.text(font,"A",sz,30,0,solid,valid ? &red_brush : &invalid_brush,&opts);
            auto* recorded = s.cb->stop_recording(s.vg,nullptr);
            check((recorded == nullptr) == valid,label,"refuse valid requests, not all uses of the new entry");
            if (recorded) s.cb->recording_destroy(recorded);
        },phase != 0)) continue;
        check(stats.gradient_glyphs == (phase == 2 ? 1u : 0u),label,"request has the expected route in the current frame");
        pixel(f,label,ink.x,ink.y,phase == 2 ? red_stops[0].color : solid,1);
    }

    // Small text takes an atlas, which older private frames cannot replay
    // even without a gradient request. Keep that ownership restriction.
    for (const auto* brush : {static_cast<const ovg_text_gradient*>(nullptr), &invalid_brush}) {
        constexpr auto label = "atlas recording keeps its pre-existing safety restriction";
        frame f;
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options observe{.stats=&stats};
        if (!p.render(label,f,[&](scene& s) {
            s.cb->start_recording(s.vg);
            s.text(font,"A",64,30,24,solid,brush,&observe);
            auto* recorded = s.cb->stop_recording(s.vg,nullptr);
            check(!recorded,label,"neither old nor invalid-brush atlas becomes a shallow replay");
            if (recorded) s.cb->recording_destroy(recorded);
        })) continue;
        check(stats.gradient_glyphs == 0,label,"does not request a gradient");
        const auto q = glm::ivec2(a_point({30,24},64,64));
        pixel(f,label,q.x,q.y,solid);
    }
}

void glow(probe& p, const fixture& font)
{
    const std::array<ovg_text_gradient_stop,2> invisible{{{0,0x000000ffu},{1,0x00ff0000u}}};
    const ovg_text_gradient transparent{{0,0},{1,0},invisible};
    text_st_t text{};
    text.text = "A";
    text.text_len = -1;
    text.pos = {80,43};
    text_style_t style{};
    style.family = font.family;
    style.fontsize = 130;
    style.color_glow = 0xff0000ffu;
    style.glow_sigma = 4;
    text_box_rt box{};
    box.baseline = 130;
    for (const auto mode : {VG_TEXT_GLOW_OUTER,VG_TEXT_GLOW_INNER}) {
        const char* label = mode == VG_TEXT_GLOW_OUTER ? "outer glow is independent of brush alpha" :
            "inner glow is independent of brush alpha";
        style.glow_mode = mode;
        style.color = 0;
        frame old, masked, glow_only;
        if (!p.render(label,old,[&](scene& s) { s.draw_text(text,style,box); })) continue;
        check(std::count_if(old.pixels.begin(),old.pixels.end(),[](auto v) {
            return (v & 0xffu) > 12 && (v & 0xffff00u) == 0;
        }) > 100,label,"legacy control really rendered a red glow");
        ovg_text_gradient_stats stats{};
        const ovg_text_gradient_test_options observe{.stats=&stats};
        if (!p.render(label,glow_only,[&](scene& s) { s.draw_text(text,style,box,&transparent,&observe); })) continue;
        check(stats.gradient_glyphs == 0,label,"style alpha zero preserves the glow-only path");
        style.color = 0xffffffffu;
        if (!p.render(label,masked,[&](scene& s) { s.draw_text(text,style,box,&transparent,&observe); })) continue;
        check(stats.gradient_glyphs == 1,label,"transparent stops still take the gradient path");
        const auto same_glow = [&](const frame& f) {
            size_t changed = 0;
            for (int y=35;y<193;++y) for (int x=80;x<222;++x)
                changed += f.at(x,y) != old.at(x,y);
            check(changed == 0,label,"independent glow matches the legacy glow-only frame");
        };
        same_glow(glow_only);
        same_glow(masked);
    }
}

#ifdef TEST_VGUI_SDL3
void subtree_recording(probe& p, const fixture& font)
{
    constexpr auto label = "recorded sibling survives failed gradient and unmarked retry";
    const std::unique_ptr<vgui_context,decltype(&vgui_destroy)> ui(vgui_create(font.family,16),vgui_destroy);
    if (!check(bool(ui),label,"create VGUI context")) return;
    vgui_context_set_size(ui.get(),640,420);
    auto* root = vgui_root(ui.get());
    vgui_widget_set_layout(root,VGUI_LAYOUT_ABSOLUTE);
    auto* text = vgui_widget_add(root,VGUI_CUSTOM,"");
    auto* sibling = vgui_widget_add(root,VGUI_CUSTOM,"");
    if (!check(text && sibling,label,"create two independent hinted subtrees")) return;
    struct context { const fixture* font; bool fail = true; int draws = 0, siblings = 0; } ctx{&font};
    vgui_widget_set_pos(text,30,12); // Keep the custom widget clear of the harness's frame marker.
    vgui_widget_set_size(text,380,400);
    vgui_widget_set_pos(sibling,440,30);
    vgui_widget_set_size(sibling,180,350);
    vgui_widget_set_recording_hint(text,1);
    vgui_widget_set_recording_hint(sibling,1);
    vgui_custom_set_draw(text,[](vgui_widget*,ovg_ctx_cb* cb,rvg_t* vg,float x,float y,float,float,float,void* ptr) {
        auto& state = *static_cast<context*>(ptr);
        ++state.draws;
        scene s{cb,vg};
        const ovg_text_gradient_test_options opts{.fail_publish=state.fail};
        s.text(*state.font,"A",400,x,y,solid,&red_brush,&opts);
    },&ctx);
    vgui_custom_set_draw(sibling,[](vgui_widget*,ovg_ctx_cb* cb,rvg_t* vg,float x,float y,float,float,float,void* ptr) {
        ++static_cast<context*>(ptr)->siblings;
        scene{cb,vg}.rect(x+20,y+20,30,20,0xffff0000u);
    },&ctx);
    const auto ink = glm::ivec2(a_point({30,12},400,400));
    for (int i=0;i<3;++i) {
        frame f;
        if (!p.render(label,f,[&](scene& s) { vgui_draw(ui.get(),s.cb,s.vg); })) continue;
        pixel(f,label,ink.x,ink.y,i == 0 ? solid : red_stops[0].color,1);
        pixel(f,label,470,59,0xffff0000u);
        check(ctx.draws == i+1 && ctx.siblings == 1,label,"failed or successful O3 is evaluated again; sibling is replayed");
        ctx.fail = false; // No mark_dirty or recording invalidation after failure.
    }
}
#endif
} // namespace text_gradient_state

void check_state(probe& p, const fixture& font)
{
    using namespace text_gradient_state;
    color_and_budget(p,font);
    preserved_path_and_effects(p,font);
    recording(p,font);
    glow(p,font);
#ifdef TEST_VGUI_SDL3
    subtree_recording(p,font);
#endif
}
