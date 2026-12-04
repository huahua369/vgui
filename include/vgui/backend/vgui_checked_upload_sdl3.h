#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <span>

struct SDL_GPUTexture;
struct vgpu_ctx_t;
struct vgpu_uploaded_texture_state;

enum class vgpu_upload_error {
	invalid, unsupported, busy, stopped, retryable,
	staging_unavailable // Device may still upload into its existing smaller slot.
};
inline constexpr std::uint32_t vgpu_upload_max_dimension = 4096; // Vulkan core minimum

// Immutable resident texture, owned by the managed device. A live token may
// outlast that device but then yields no handle. Use only on the owner thread.
class vgpu_uploaded_texture {
public:
	vgpu_uploaded_texture() noexcept = default;
	vgpu_uploaded_texture(vgpu_uploaded_texture&&) noexcept = default;
	vgpu_uploaded_texture& operator=(vgpu_uploaded_texture&&) noexcept;
	~vgpu_uploaded_texture();

	vgpu_uploaded_texture(const vgpu_uploaded_texture&) = delete;
	vgpu_uploaded_texture& operator=(const vgpu_uploaded_texture&) = delete;

	// Borrow for a live, admitted context on this device. Submit or discard
	// recordings and finish native unregistration before resetting the token.
	SDL_GPUTexture* get(vgpu_ctx_t* ctx) const noexcept;
	void reset() noexcept;

private:
	friend std::expected<vgpu_uploaded_texture, vgpu_upload_error> vgpu_upload_rgba8(
		vgpu_ctx_t*, std::uint32_t, std::uint32_t, std::span<const std::uint8_t>);
	explicit vgpu_uploaded_texture(std::shared_ptr<vgpu_uploaded_texture_state> state) noexcept;
	std::shared_ptr<vgpu_uploaded_texture_state> state_;
};

// Upload tightly packed, top-down, straight RGBA8 and store premultiplied
// RGBA8_UNORM. Synchronous; no active encoders on the managed Vulkan device
// and no reentrancy. Does not register a native binding or touch frame fences.
std::expected<vgpu_uploaded_texture, vgpu_upload_error> vgpu_upload_rgba8(
	vgpu_ctx_t* ctx, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba);
