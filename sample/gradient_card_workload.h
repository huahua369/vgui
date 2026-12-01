#pragma once

#include "ovg.h"
#include "ovg_text_gradient.h"
#include "gpu_test_util.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace card_workload {
inline constexpr int cols = 8, cell_w = 360, cell_h = 72;
inline constexpr int target_w = cols * cell_w, target_h = 25 * cell_h;
struct specimen { const char* text; int size; };
// Exact regular-face titles, captions and body excerpts from vgui_richtext_demo.
// We measure the ordinary body, not the card chrome, wrapping, decorations or emoji.
inline constexpr std::array<specimen,10> bank{{
    {"IRON ATLAS",52}, {"SOLID",13}, {"METALLIC",13}, {"COLOR EMOJI",13},
    {"01 / TYPOGRAPHY",15}, {"02 / DECORATIONS",15}, {"03 / GLOW",15}, {"04 / AUTO WRAP",15},
    {"Dotted / Dashed / Wavy",23}, {"After the hard break.",17}
}};
inline constexpr specimen incoming{"Warm + Cool + caf\xc3\xa9",23};
struct card_run { const char* text; int size; float x,y; int paint_width,baseline; };
using runs_t = std::vector<card_run>;
using brush_t = std::array<ovg_text_gradient_stop,6>;
inline constexpr brush_t gold{{{0,0xFF225EADu},{.28f,0xFF89D9FFu},{.45f,0xFFE0F8FFu},
    {.53f,0xFF2B568Bu},{.72f,0xFF3895D7u},{1,0xFF9AD6FFu}}};

inline runs_t layout(font_familys_t* family, int count, bool replace_last) {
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

struct request {
    ovg_ctx_cb* cb;
    font_familys_t* family;
    const runs_t& runs;
    const brush_t& paint;
    bool plain;
    bool atlas{};
    size_t* shape_misses{}; // Optional untimed observation, not part of a timing trial.
};
inline void encode(void* opaque, rvg_t* vg) {
    const auto& [cb,family,runs,paint,plain,atlas,shape_misses] = *static_cast<const request*>(opaque);
    const ovg_text_gradient brush{{0,0},{1,0},paint,atlas};
    for (const auto& r : runs) {
        text_st_t text{}; text.pos={r.x,r.y}; text.text=r.text; text.text_len=-1;
        text_style_t st{}; st.family=family; st.fontsize=float(r.size); st.color=0xffffffff;
        text_box_rt box{}; box.rc.z=r.paint_width; box.baseline=r.baseline;
        if (plain) cb->add_text(vg,&text,&st,&box);
        else if (shape_misses) {
            ovg_text_gradient_stats stats{};
            const ovg_text_gradient_test_options observe{.stats=&stats};
            ovg_add_text_gradient(vg,&text,&st,&box,&brush,&observe);
            *shape_misses += stats.shaped;
        }
        else ovg_add_text_gradient(vg,&text,&st,&box,&brush);
    }
}

inline int channel(uint32_t pixel, int shift) { return int((pixel >> shift) & 255); }

inline int expected_gray(int lo, int hi, double t) {
    const auto linear = [](int byte) {
        const double s = byte / 255.;
        return s <= .04045 ? s / 12.92 : std::pow((s + .055) / 1.055, 2.4);
    };
    const double c = std::lerp(linear(lo), linear(hi), std::clamp(t, 0., 1.));
    return static_cast<int>(std::lround(255. * (c <= .0031308 ? c * 12.92 : 1.055 * std::pow(c, 1./2.4) - .055)));
}

inline bool near_pixel(uint32_t pixel, uint32_t expected, int tolerance) {
    for (int shift = 0; shift != 32; shift += 8)
        if (std::abs(channel(pixel, shift) - channel(expected, shift)) > tolerance) return false;
    return true;
}

// Independent color oracle: linear-light interpolation of the six straight
// sRGB stops, then premultiplied by coverage from the white-text readback.
inline uint32_t expected_color(const brush_t& brush, double u) {
    u=std::clamp(u,0.,1.);
    size_t i=1;
    while (i+1<brush.size() && u>brush[i].offset) ++i;
    const double t=(u-brush[i-1].offset)/(brush[i].offset-brush[i-1].offset);
    uint32_t c=0xff000000;
    for(int shift : {0,8,16})
        c |= uint32_t(expected_gray(channel(brush[i-1].color,shift),channel(brush[i].color,shift),t))<<shift;
    return c;
}

inline bool matches(const std::vector<uint32_t>& pixels, const runs_t& runs,
    const std::vector<uint8_t>& alpha, const brush_t& brush, const char* label,
    bool mask, bool cached_mesh = false, bool diagnose = true) {
    if (pixels.size() != size_t(target_w)*target_h || alpha.size() != pixels.size()) return false;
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
        // Cached mesh translations can flip a rare triangle boundary.
        if (ink<10 || (mask && alpha_edges<3) || error>(cached_mesh ? (std::max)(1,ink/1000) : 0)) {
            if (diagnose) std::fprintf(stderr,"Card pixel mismatch %s #%zu '%s': %d / %d ink, %d fractional pixels\n",
                label,j,r.text,error,ink,alpha_edges);
            return false;
        }
    }
    return true;
}
} // namespace card_workload
