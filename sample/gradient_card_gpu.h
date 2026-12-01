#pragma once
// Offscreen Vulkan benchmark only. No OVG renderer state or persistent text textures.
#include <SDL3/SDL_gpu.h>
#include "ovg_text_gradient.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
struct stats { size_t draws{}, geometry_bytes{}, uniform_bytes{}, atlas_upload_bytes{}, atlas_live_bytes{}, staging_capacity_bytes{}; };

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

    bool open(SDL_GPUDevice* device, int width, int height) {
        if (gpu || !device || width <= 0 || height <= 0)
            return SDL_SetError("Invalid card renderer open");
        gpu = device;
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
                const auto& p = cache[u.slot];
                SDL_GPUTextureTransferInfo src{staging, u.offset};
                SDL_GPUTextureRegion dst{};
                dst.texture = p.texture;
                dst.w = p.width;
                dst.h = p.height;
                dst.d = 1;
                SDL_UploadToGPUTexture(pass, &src, &dst, false);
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
            cache[u.slot].revision = u.source->revision;
            cache[u.slot].ready = true;
        }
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
    };
    struct upload { const page* source; size_t slot; uint32_t offset; };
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
            if (r->ready && r->width == p.width && r->height == p.height && r->revision == p.revision) continue;
            const auto len = uint32_t(row * p.height);
            if (!p.pixels || bytes > UINT32_MAX - len) return SDL_SetError("Missing or oversized card atlas upload");
            if (r->width != p.width || r->height != p.height) {
                auto* t = texture(p.width, p.height, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
                if (!t) return false;
                if (r->texture) SDL_ReleaseGPUTexture(gpu, r->texture);
                r->texture = t;
                r->width = p.width;
                r->height = p.height;
            }
            r->ready = false; // Only a successful queue submission publishes the revision.
            uploads.push_back({&p, size_t(r - cache.data()), bytes});
            frame.atlas_upload_bytes += len;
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
            const auto& p = *u.source;
            const auto* src = static_cast<const uint8_t*>(p.pixels);
            const size_t row = size_t(p.width) * 4;
            if (p.stride == row) std::memcpy(dst + u.offset, src, row * p.height);
            else for (uint32_t y = 0; y < p.height; ++y)
                std::memcpy(dst + u.offset + y * row, src + size_t(y) * p.stride, row);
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
