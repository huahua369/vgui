#pragma once
// Offscreen Vulkan benchmark only. No OVG renderer state or persistent text textures.
#include <SDL3/SDL_gpu.h>
#include "ovg_text_gradient.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace card_gpu {

struct vertex { float x, y, u, v; };
struct batch { size_t first_index, index_count; float origin_x, paint_width; vg_image_t* atlas; };
struct page { vg_image_t* key; const void* pixels; uint32_t width, height, stride; uint64_t revision; };
struct scene {
    std::vector<vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<batch> batches;
    std::vector<page> pages;
};
enum class atlas_upload { full_page, dirty_bounds, recorded_writes };
struct stats {
    size_t draws{}, geometry_bytes{}, uniform_bytes{}, atlas_upload_bytes{}, atlas_live_bytes{}, staging_capacity_bytes{};
    size_t atlas_copies{}, atlas_shadow_bytes{}, atlas_log_bytes{}, atlas_merged_writes{};
};

namespace detail {
#include "gradient_card_shaders/card_spv.inc"
}

// One renderer per trial; the device outlives it. Caller drains the previous submit
// before reusing these staging resources. A non-null atlas key must be declared in
// scene.pages each frame; its BGRA8 pixels are needed only for new/changed revisions.
struct renderer {
    renderer() = default;
    renderer(const renderer&) = delete;
    renderer& operator=(const renderer&) = delete;
    ~renderer() { close(); }

    bool open(SDL_GPUDevice* device, int width, int height, atlas_upload mode = atlas_upload::full_page) {
        if (gpu || !device || width <= 0 || height <= 0)
            return SDL_SetError("Invalid card renderer open");
        gpu = device;
        upload_mode = mode;
        if (mode == atlas_upload::recorded_writes) writes = std::make_unique<write_history>();
        view[0] = 2.f / width;
        view[1] = -2.f / height;
        auto* vs = shader(detail::card_vert, SDL_GPU_SHADERSTAGE_VERTEX, 0);
        auto* fs = vs ? shader(detail::card_frag, SDL_GPU_SHADERSTAGE_FRAGMENT, 1) : nullptr;
        if (fs) pipeline = create_pipeline(vs, fs);
        if (fs) SDL_ReleaseGPUShader(gpu, fs);
        if (vs) SDL_ReleaseGPUShader(gpu, vs);
        if (pipeline) {
            SDL_GPUSamplerCreateInfo si{};
            // Match vgpu's CPU glyph atlas sampler, including fractional placements.
            si.min_filter = si.mag_filter = SDL_GPU_FILTER_NEAREST;
            si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
            sampler = SDL_CreateGPUSampler(gpu, &si);
        }
        // A valid descriptor is required even when the uniform mesh branch never
        // samples it. This 1-texel stand-in is not a glyph atlas and has no payload.
        if (sampler) mesh_binding = texture(1, 1, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
        if (mesh_binding) return true;
        close();
        return false;
    }

    // One event per tracked blit/packer revision, with a stable page key for the trial.
    void note_write(const vg_image_t* key, uint64_t revision, uint32_t x, uint32_t y, uint32_t w, uint32_t h) noexcept {
        if (!writes) return;
        auto& log = *writes;
        log.events[log.next] = {key, revision, {x,y,w,h}};
        log.next = (log.next + 1) % log.events.size();
        if (log.count < log.events.size()) ++log.count;
    }

    bool submit(SDL_GPUTexture* target, const scene& s, std::span<const ovg_text_gradient_stop> stops, stats& out) {
        out = {};
        if (!pipeline || !target) return SDL_SetError("Invalid card renderer target");
        paint uniform{};
        if (!decode(stops, uniform)) return false;
        if (s.vertices.size() > UINT32_MAX / sizeof(vertex) || s.indices.size() > UINT32_MAX / sizeof(uint32_t))
            return SDL_SetError("Card geometry exceeds SDL buffer limits");
        const auto vb = uint32_t(s.vertices.size() * sizeof(vertex));
        const auto ib = uint32_t(s.indices.size() * sizeof(uint32_t));
        if (vb > UINT32_MAX - ib) return SDL_SetError("Card staging overflow");
        uint32_t bytes = vb + ib;
        stats frame{};
        frame.geometry_bytes = bytes;
        if (!prepare_pages(s, bytes, frame)) return false;
        for (const auto& b : s.batches) {
            if (!vb || !b.index_count || b.index_count % 3 || b.first_index > s.indices.size() ||
                b.index_count > s.indices.size() - b.first_index || !std::isfinite(b.origin_x) ||
                !std::isfinite(b.paint_width) || b.paint_width <= 0)
                return SDL_SetError("Invalid card batch range or brush");
            if (b.atlas) {
                const auto* p = find(b.atlas);
                if (!p || !p->listed) return SDL_SetError("Card batch has no declared atlas page");
            }
        }
        if (!grow(vertices, vb, SDL_GPU_BUFFERUSAGE_VERTEX) || !grow(indices, ib, SDL_GPU_BUFFERUSAGE_INDEX) ||
            !stage(s, vb, ib, bytes)) return false;
        frame.staging_capacity_bytes = staging_capacity;

        auto* cmd = SDL_AcquireGPUCommandBuffer(gpu);
        if (!cmd) return false;
        if (bytes) {
            auto* pass = SDL_BeginGPUCopyPass(cmd);
            if (!pass) { SDL_CancelGPUCommandBuffer(cmd); return false; }
            copy_buffer(pass, vertices.ptr, 0, vb);
            copy_buffer(pass, indices.ptr, vb, ib);
            for (const auto& u : uploads) {
                if (!u.rect.w) continue;
                const auto& p = cache[u.slot];
                SDL_GPUTextureTransferInfo src{staging, u.offset};
                SDL_GPUTextureRegion dst{};
                dst.texture = p.texture;
                dst.x = u.rect.x;
                dst.y = u.rect.y;
                dst.w = u.rect.w;
                dst.h = u.rect.h;
                dst.d = 1;
                SDL_UploadToGPUTexture(pass, &src, &dst, false);
                frame.atlas_upload_bytes += size_t(dst.w) * dst.h * 4;
                ++frame.atlas_copies;
            }
            SDL_EndGPUCopyPass(pass);
        }
        SDL_GPUColorTargetInfo color{};
        color.texture = target;
        color.load_op = SDL_GPU_LOADOP_CLEAR;
        color.store_op = SDL_GPU_STOREOP_STORE;
        auto* pass = SDL_BeginGPURenderPass(cmd, &color, 1, nullptr);
        if (!pass) { SDL_CancelGPUCommandBuffer(cmd); return false; }
        if (!s.batches.empty()) {
            SDL_BindGPUGraphicsPipeline(pass, pipeline);
            const SDL_GPUBufferBinding v{vertices.ptr, 0}, i{indices.ptr, 0};
            SDL_BindGPUVertexBuffers(pass, 0, &v, 1);
            SDL_BindGPUIndexBuffer(pass, &i, SDL_GPU_INDEXELEMENTSIZE_32BIT);
            SDL_PushGPUVertexUniformData(cmd, 0, view, sizeof(view));
            frame.uniform_bytes += sizeof(view);
            for (const auto& draw : s.batches) {
                const SDL_GPUTextureSamplerBinding binding{draw.atlas ? find(draw.atlas)->texture : mesh_binding, sampler};
                SDL_BindGPUFragmentSamplers(pass, 0, &binding, 1);
                uniform.x = draw.origin_x;
                uniform.width = draw.paint_width;
                uniform.use_atlas = uint32_t(draw.atlas != nullptr);
                SDL_PushGPUFragmentUniformData(cmd, 0, &uniform, sizeof(uniform));
                SDL_DrawGPUIndexedPrimitives(pass, uint32_t(draw.index_count), 1, uint32_t(draw.first_index), 0, 0);
                ++frame.draws;
                frame.uniform_bytes += sizeof(uniform);
            }
        }
        SDL_EndGPURenderPass(pass);
        if (!SDL_SubmitGPUCommandBuffer(cmd)) return false;
        for (const auto& u : uploads) {
            auto& r = cache[u.slot];
            if (upload_mode == atlas_upload::dirty_bounds && u.rect.w) {
                const size_t stride = size_t(r.width) * 4;
                r.shadow.resize(stride * r.height);
                auto* dst = r.shadow.data() + stride * u.rect.y + size_t(u.rect.x) * 4;
                copy_rect(dst, stride, *u.source, u.rect);
            }
            r.revision = u.source->revision;
            r.ready = true;
        }
        for (const auto& r : cache) frame.atlas_shadow_bytes += r.shadow.capacity();
        if (writes) frame.atlas_log_bytes = sizeof(*writes);
        out = frame;
        return true;
    }

private:
    struct paint { float x, width; uint32_t use_atlas, padding; float stops[6][4]; };
    static_assert(offsetof(paint, stops) == 16 && sizeof(paint) == 112 && sizeof(vertex) == 16);
    struct buffer { SDL_GPUBuffer* ptr{}; uint32_t capacity{}; };
    struct resident {
        vg_image_t* key{};
        SDL_GPUTexture* texture{};
        uint32_t width{}, height{};
        uint64_t revision{};
        bool ready{}, listed{};
        std::vector<uint8_t> shadow; // packed BGRA of the last successful submit, experiment only
    };
    struct region { uint32_t x, y, w, h; };
    struct write_event { const vg_image_t* key; uint64_t revision; region rect; };
    struct write_history {
        std::array<write_event, 128> events;
        size_t next = 0, count = 0;
    };
    struct upload { const page* source; size_t slot; uint32_t offset; region rect; };
    atlas_upload upload_mode = atlas_upload::full_page;
    std::unique_ptr<write_history> writes;
    SDL_GPUDevice* gpu{};
    SDL_GPUGraphicsPipeline* pipeline{};
    SDL_GPUSampler* sampler{};
    SDL_GPUTexture* mesh_binding{};
    SDL_GPUTransferBuffer* staging{};
    uint32_t staging_capacity{};
    buffer vertices, indices;
    float view[4]{0, 0, -1, 1};
    std::vector<resident> cache;
    std::vector<upload> uploads;

    static float linear(int byte) {
        const float s = byte / 255.f;
        return s <= .04045f ? s / 12.92f : std::pow((s + .055f) / 1.055f, 2.4f);
    }

    static bool decode(std::span<const ovg_text_gradient_stop> stops, paint& u) {
        if (stops.size() != 6 || stops.front().offset != 0.f || stops.back().offset != 1.f)
            return SDL_SetError("Card benchmark requires six stops spanning [0,1]");
        float previous = -1.f;
        for (size_t i = 0; i < stops.size(); ++i) {
            const auto [offset, color] = stops[i];
            if (!(offset > previous) || color >> 24 != 255)
                return SDL_SetError("Card benchmark stops must be increasing and opaque");
            for (int c = 0; c < 3; ++c) u.stops[i][c] = linear((color >> (8*c)) & 255);
            u.stops[i][3] = previous = offset;
        }
        return true;
    }

    template<size_t N>
    SDL_GPUShader* shader(const uint32_t (&words)[N], SDL_GPUShaderStage stage, uint32_t samplers) {
        SDL_GPUShaderCreateInfo info{};
        info.code = reinterpret_cast<const Uint8*>(words);
        info.code_size = sizeof(words);
        info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        info.entrypoint = "main";
        info.stage = stage;
        info.num_uniform_buffers = 1;
        info.num_samplers = samplers;
        return SDL_CreateGPUShader(gpu, &info);
    }

    SDL_GPUGraphicsPipeline* create_pipeline(SDL_GPUShader* vs, SDL_GPUShader* fs) {
        const SDL_GPUVertexBufferDescription layout{0, sizeof(vertex), SDL_GPU_VERTEXINPUTRATE_VERTEX, 0};
        const SDL_GPUVertexAttribute attrs[]{
            {0, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(vertex, x)},
            {1, 0, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, offsetof(vertex, u)}
        };
        SDL_GPUColorTargetDescription target{};
        target.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        auto& blend = target.blend_state;
        blend.enable_blend = true;
        blend.src_color_blendfactor = blend.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        blend.dst_color_blendfactor = blend.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        blend.color_blend_op = blend.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs;
        info.fragment_shader = fs;
        info.vertex_input_state = {&layout, 1, attrs, 2};
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &target;
        info.target_info.num_color_targets = 1;
        return SDL_CreateGPUGraphicsPipeline(gpu, &info);
    }

    SDL_GPUTexture* texture(uint32_t w, uint32_t h, SDL_GPUTextureFormat fmt) {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = fmt;
        info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
        info.width = w;
        info.height = h;
        info.layer_count_or_depth = info.num_levels = 1;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        return SDL_CreateGPUTexture(gpu, &info);
    }

    resident* find(vg_image_t* key) {
        for (auto& p : cache) if (p.key == key) return &p;
        return nullptr;
    }

    static region difference(const page& p, const resident& r) {
        // Revision says *when* to scan, not *where*. Compare only actual BGRA pixels,
        // including transparent writes; unrelated rows and source padding do not transfer.
        const auto* src = static_cast<const uint8_t*>(p.pixels);
        const size_t row = size_t(p.width) * 4;
        uint32_t left = p.width, right = 0, top = p.height, bottom = 0;
        for (uint32_t y = 0; y < p.height; ++y) {
            const auto* a = src + size_t(y) * p.stride;
            const auto* b = r.shadow.data() + size_t(y) * row;
            if (std::memcmp(a, b, row) == 0) continue;
            uint32_t lo = 0, hi = p.width;
            while (std::memcmp(a + size_t(lo) * 4, b + size_t(lo) * 4, 4) == 0) ++lo;
            while (std::memcmp(a + size_t(hi - 1) * 4, b + size_t(hi - 1) * 4, 4) == 0) --hi;
            left = (std::min)(left, lo);
            right = (std::max)(right, hi);
            top = (std::min)(top, y);
            bottom = y + 1;
        }
        return right ? region{left, top, right - left, bottom - top} : region{};
    }

    bool written_bounds(const page& p, uint64_t from, region& out) const {
        const auto& log = *writes;
        if (p.revision - from > log.count) return false;
        auto expected = p.revision;
        uint32_t left = p.width, top = p.height, right = 0, bottom = 0;
        for (size_t i = 0; i < log.count; ++i) {
            const auto& e = log.events[(log.next + log.events.size() - 1 - i) % log.events.size()];
            if (e.key != p.key) continue;
            const auto [x,y,w,h] = e.rect;
            // An unobserved or evicted revision cannot be repaired by a partial upload.
            if (e.revision != expected || !w || !h || x >= p.width || y >= p.height ||
                w > p.width - x || h > p.height - y) return false;
            left = (std::min)(left, x); top = (std::min)(top, y);
            right = (std::max)(right, x+w); bottom = (std::max)(bottom, y+h);
            if (--expected == from) {
                out = {left, top, right - left, bottom - top};
                return true;
            }
        }
        return false;
    }

    static void copy_rect(uint8_t* dst, size_t stride, const page& p, region rect) {
        const auto* src = static_cast<const uint8_t*>(p.pixels) + size_t(rect.y) * p.stride + size_t(rect.x) * 4;
        const size_t row = size_t(rect.w) * 4;
        if (p.stride == row && stride == row) std::memcpy(dst, src, row * rect.h);
        else for (uint32_t y = 0; y < rect.h; ++y)
            std::memcpy(dst + y * stride, src + size_t(y) * p.stride, row);
    }

    bool prepare_pages(const scene& s, uint32_t& bytes, stats& frame) {
        uploads.clear();
        for (auto& r : cache) r.listed = false;
        for (const auto& p : s.pages) {
            const uint64_t row = uint64_t(p.width) * 4;
            if (!p.key || !row || !p.height || row > p.stride || row * p.height > UINT32_MAX ||
                uint64_t(p.stride) * p.height > SIZE_MAX)
                return SDL_SetError("Invalid BGRA8 card atlas page");
            auto* r = find(p.key);
            if (!r) { cache.push_back({p.key}); r = &cache.back(); }
            if (r->listed) return SDL_SetError("Duplicate card atlas page");
            r->listed = true;
            const bool same_size = r->width == p.width && r->height == p.height;
            if (r->ready && same_size && r->revision == p.revision) continue;
            if (!p.pixels) return SDL_SetError("Missing card atlas pixels");
            auto rect = region{0, 0, p.width, p.height};
            if (r->ready && same_size && p.revision > r->revision) {
                if (upload_mode == atlas_upload::dirty_bounds) rect = difference(p, *r);
                else if (writes && written_bounds(p, r->revision, rect))
                    frame.atlas_merged_writes += size_t(p.revision - r->revision);
            }
            const auto len = uint32_t(size_t(rect.w) * rect.h * 4);
            if (bytes > UINT32_MAX - len) return SDL_SetError("Card atlas staging overflow");
            if (!same_size) {
                auto* t = texture(p.width, p.height, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
                if (!t) return false;
                if (r->texture) SDL_ReleaseGPUTexture(gpu, r->texture);
                r->texture = t;
                r->width = p.width;
                r->height = p.height;
            }
            if (upload_mode == atlas_upload::dirty_bounds && rect.w) r->shadow.reserve(size_t(row) * p.height);
            r->ready = false; // Only a successful queue submission publishes the revision.
            uploads.push_back({&p, size_t(r - cache.data()), bytes, rect});
            bytes += len;
        }
        for (const auto& r : cache) frame.atlas_live_bytes += size_t(r.width) * r.height * 4;
        return true;
    }

    bool grow(buffer& b, uint32_t size, SDL_GPUBufferUsageFlags usage) {
        if (size <= b.capacity) return true;
        SDL_GPUBufferCreateInfo info{usage, size};
        auto* p = SDL_CreateGPUBuffer(gpu, &info);
        if (!p) return false;
        if (b.ptr) SDL_ReleaseGPUBuffer(gpu, b.ptr);
        b = {p, size};
        return true;
    }

    bool stage(const scene& s, uint32_t vb, uint32_t ib, uint32_t bytes) {
        if (!bytes) return true;
        if (bytes > staging_capacity) {
            SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes};
            auto* p = SDL_CreateGPUTransferBuffer(gpu, &info);
            if (!p) return false;
            if (staging) SDL_ReleaseGPUTransferBuffer(gpu, staging);
            staging = p;
            staging_capacity = bytes;
        }
        auto* dst = static_cast<uint8_t*>(SDL_MapGPUTransferBuffer(gpu, staging, false));
        if (!dst) return false;
        if (vb) std::memcpy(dst, s.vertices.data(), vb);
        if (ib) std::memcpy(dst + vb, s.indices.data(), ib);
        for (const auto& u : uploads) {
            if (u.rect.w) copy_rect(dst + u.offset, size_t(u.rect.w) * 4, *u.source, u.rect);
        }
        SDL_UnmapGPUTransferBuffer(gpu, staging);
        return true;
    }

    void copy_buffer(SDL_GPUCopyPass* pass, SDL_GPUBuffer* dest, uint32_t offset, uint32_t bytes) {
        if (!bytes) return;
        const SDL_GPUTransferBufferLocation src{staging, offset};
        const SDL_GPUBufferRegion dst{dest, 0, bytes};
        SDL_UploadToGPUBuffer(pass, &src, &dst, false);
    }

    void close() {
        if (!gpu) return;
        for (auto& p : cache) if (p.texture) SDL_ReleaseGPUTexture(gpu, p.texture);
        if (indices.ptr) SDL_ReleaseGPUBuffer(gpu, indices.ptr);
        if (vertices.ptr) SDL_ReleaseGPUBuffer(gpu, vertices.ptr);
        if (staging) SDL_ReleaseGPUTransferBuffer(gpu, staging);
        if (mesh_binding) SDL_ReleaseGPUTexture(gpu, mesh_binding);
        if (sampler) SDL_ReleaseGPUSampler(gpu, sampler);
        if (pipeline) SDL_ReleaseGPUGraphicsPipeline(gpu, pipeline);
        gpu = nullptr;
        pipeline = nullptr;
        sampler = nullptr;
    }
};
} // namespace card_gpu
