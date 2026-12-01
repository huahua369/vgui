#pragma once

// Benchmark only: a caller-owned, immutable, single-face DejaVu Sans family and
// its font cache outlive one encoder/trial. No changes to either cache while a
// scene is in flight. Submit the scene before building the next frame.
#include <glm/glm.hpp>
#include "ovg.h"
#include "ovg_fonts.h"
#include "ovg_colr_mesh.h"
#include "gradient_card_gpu.h"

#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace card_encode {

enum class route { mesh, cached, mask }; // mesh is submitted by the production renderer, never here.
struct stats {
    size_t shape_hits{}, shape_misses{};        // run lookups this frame
    size_t cached_hits{}, cached_misses{};      // ink glyph lookups this frame
    size_t mask_glyphs{};                       // actual atlas quads emitted
    size_t cached_vertex_bytes{}, cached_index_bytes{}; // retained local XY/index capacities, not RSS
};

class encoder {
    struct local_mesh {
        std::vector<glm::vec2> xy;
        std::vector<uint32_t> indices;
    };
    struct held_page {
        std::shared_ptr<ovg_image_data> image;
        std::shared_ptr<const uint64_t> revision;
    };
    font_familys_t* family;
    using shape_key = std::pair<int, std::string>;
    shape_key query; // reused string capacity on warm frames, as in OVG text_run_cache_cx
    std::map<shape_key, std::unique_ptr<vg_text_run_cx>> shapes;
    // For this pinned font cache each GRAY RASTER entry is specific to (face, glyph ID, ppem).
    std::unordered_map<const glyph_atlas_entry*, local_mesh> meshes;
    size_t vertex_bytes{}, index_bytes{};
    std::vector<held_page> pages;

    template<class Run>
    vg_text_run_cx* lookup(const Run& spec, stats& s) {
        query.first = spec.size;
        query.second.assign(spec.text);
        auto it = shapes.find(query);
        if (it != shapes.end()) {
            ++s.shape_hits;
            return it->second.get();
        }
        text_style_t st{};
        st.family = family;
        st.fontsize = static_cast<float>(spec.size);
        st.min_subpixel = 0; // positive ppem can never select OVG's separate LCD glyph cache
        st.color = 0xffffffffu;
        text_box_rt box{}; // no wrapping or alignment. Translation/baseline/paint width are per draw.
        text_st_t text{};
        text.text = spec.text;
        text.text_len = -1;
        auto run = std::make_unique<vg_text_run_cx>();
        if (!new_text_run(run.get(), &text, &st, &box) || !run->glyph_count()) return nullptr;
        run->_tt.text = nullptr; // neither shape cache nor draw-list assembly needs the caller's string again
        ++s.shape_misses;
        return shapes.emplace(query, std::move(run)).first->second.get();
    }

    const local_mesh* mesh_for(const glyph_draw_cmd& cmd, ovg_colr::mesh& scratch,
                               ovg_colr::text_mesh_workspace& workspace, stats& s) {
        const auto* e = cmd.entry;
        if (auto it = meshes.find(e); it != meshes.end()) {
            ++s.cached_hits;
            return &it->second;
        }
        // Same packed outline, scale, adaptive flattening, nonzero winding and libtess2
        // path as O3 text_gradient_draw::try_glyph, but translated only at assembly time.
        // The O3 helper requires a brush; discard its color/UV and retain *only* XY/indices.
        if (!e->path_size || !e->path_data || e->em_units <= 0) return nullptr;
        const double scale = double(cmd.fontsize) / e->em_units;
        const glm::dmat3 glyph(scale,0,0, 0,scale,0, 0,0,1);
        vg_gradient_t dummy{};
        dummy.count = 2;
        dummy.stops[1] = 1;
        if (ovg_colr::prepare_text_gradient_mesh(scratch, workspace, {e->path_data, e->path_size},
                glyph, glm::dvec3(0), dummy) != ovg_colr_result::none || scratch.indices.empty()) return nullptr;
        local_mesh local;
        local.xy.reserve(scratch.vertices.size());
        for (const auto& v : scratch.vertices) local.xy.push_back(v.pos);
        local.indices.assign(scratch.indices.begin(), scratch.indices.end());
        vertex_bytes += local.xy.capacity() * sizeof(glm::vec2);
        index_bytes += local.indices.capacity() * sizeof(uint32_t);
        ++s.cached_misses;
        return &meshes.emplace(e, std::move(local)).first->second;
    }

    bool hold(const glyph_atlas_entry& e) {
        for (const auto& p : pages) if (p.image.get() == e.atlas_img) return true;
        held_page p;
        // Same aliasing shared_ptr / packer revision used by ovg_get_scoped_atlas,
        // directly from the glyph cache since this path never records an OVG canvas.
        p.image = retain_glyph_atlas(e, &p.revision);
        if (!p.image || !p.revision || !p.image->data || p.image->width <= 0 || p.image->height <= 0 ||
            p.image->format != 1 || p.image->stride < int64_t(p.image->width) * 4) return false;
        pages.push_back(std::move(p));
        return true;
    }

public:
    explicit encoder(font_familys_t* f) : family(f) {}

    // Runs may be std::span<const card_run> or its backing container. No frame
    // or run geometry is retained; both routes walk the actual shaped glyphs anew.
    template<class Runs>
    bool build(route path, const Runs& runs, card_gpu::scene& out, stats& s) {
        out.vertices.clear(); out.indices.clear(); out.batches.clear(); out.pages.clear();
        pages.clear(); s = {};
        if ((path != route::cached && path != route::mask) || !family || family->count != 1 ||
            !family->familys || !family->familys[0]) return false;
        // The temporary tessellation arena is only allocated on a miss and is not resident after build().
        ovg_colr::mesh scratch(vg_get_default_allocator());
        ovg_colr::text_mesh_workspace workspace(vg_get_default_allocator());
        for (const auto& r : runs) {
            if (!r.text || !*r.text || r.size <= 0 || r.paint_width <= 0 ||
                !std::isfinite(r.x) || !std::isfinite(r.y)) return false;
            auto* shaped = lookup(r, s);
            if (!shaped) return false;
            const float x = std::trunc(r.x), y = std::trunc(r.y) + r.baseline;
            auto& list = shaped->drawable;
            list.clear();
            shaped->populate_draw_list(list, x, y, 0xffffffffu, vg_text_run_cx::COLOR_BODY);
            const size_t run_start = out.batches.size();
            for (const auto& cmd : list.cmds) {
                // Fail rather than timing a different font, a color glyph, or a fallback.
                const auto* e = cmd.entry;
                if (cmd.type != glyph_draw_cmd::RASTER || !e || !e->atlas_img || e->has_color || e->colr ||
                    e->font != family->familys[0]->font) return false;
                auto* atlas = path == route::mask ? e->atlas_img : nullptr;
                if (out.batches.size() == run_start || out.batches.back().atlas != atlas) {
                    if (atlas && !hold(*e)) return false;
                    out.batches.push_back({out.indices.size(), 0, x, static_cast<float>(r.paint_width), atlas});
                }
                const size_t base = out.vertices.size();
                if (base > UINT32_MAX) return false;
                if (path == route::cached) {
                    const auto* m = mesh_for(cmd, scratch, workspace, s);
                    if (!m || m->xy.size() > UINT32_MAX - base) return false;
                    for (const auto& p : m->xy) out.vertices.push_back({cmd.pos.x+p.x, cmd.pos.y+p.y, 0, 0});
                    for (auto i : m->indices) out.indices.push_back(static_cast<uint32_t>(base) + i);
                } else {
                    if (4 > UINT32_MAX - base) return false;
                    // Exactly OVG build_raster_batches bearing signs, ordering and normalized atlas coordinates.
                    const float l = cmd.pos.x + e->offset.x, t = cmd.pos.y - e->offset.y;
                    const float right = l + cmd.size.x, bottom = t + cmd.size.y;
                    const auto uv = cmd.uv_rect;
                    out.vertices.insert(out.vertices.end(), {{l,t,uv.x,uv.y}, {right,t,uv.z,uv.y},
                        {right,bottom,uv.z,uv.w}, {l,bottom,uv.x,uv.w}});
                    const auto b = static_cast<uint32_t>(base);
                    out.indices.insert(out.indices.end(), {b,b+1,b+2,b,b+2,b+3});
                    ++s.mask_glyphs;
                }
                out.batches.back().index_count = out.indices.size() - out.batches.back().first_index;
            }
        }
        // Shaping later runs may add glyphs to an earlier page. Snapshot the FINAL
        // revision, never the revision observed when encountering the first glyph.
        for (const auto& p : pages) out.pages.push_back({p.image.get(), p.image->data,
            static_cast<uint32_t>(p.image->width), static_cast<uint32_t>(p.image->height),
            static_cast<uint32_t>(p.image->stride), *p.revision});
        s.cached_vertex_bytes = vertex_bytes;
        s.cached_index_bytes = index_bytes;
        return true;
    }
};

} // namespace card_encode
