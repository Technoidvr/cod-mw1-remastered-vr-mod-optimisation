#pragma once

#include "component/d3d11.hpp"
#include <d3d11.h>
#include <cstdint>

namespace vr::eye_dlss_upscaler
{
	// Experimental per-eye NVIDIA DLSS Super Resolution upscaler (D3D11 native + DXVK Vulkan via NGX).
	// Dynamically loads _nvngx.dll at runtime so AMD/Intel GPUs have zero overhead or dependency.
	[[nodiscard]] bool is_enabled() noexcept;

	[[nodiscard]] bool upscale_eye(std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* source,
		std::uint32_t display_width,
		std::uint32_t display_height,
		ID3D11Texture2D*& out_upscaled) noexcept;
}
