#pragma once

#include "component/d3d11.hpp"
#include "openxr_dispatch.hpp"

#include <d3d11.h>
#include <cstdint>

namespace vr::eye_framegen
{
	// Experimental VR Frame Generation via Async 90/120Hz OpenXR hardware ATW.
	// Runs on DXVK Vulkan across AMD, NVIDIA, and Intel GPUs. Mutually exclusive with AER/Half-Rate.
	[[nodiscard]] bool active() noexcept;
	[[nodiscard]] int max_generated_frames() noexcept;
	[[nodiscard]] const char* last_reason_str() noexcept;
	void log_event(const char* message) noexcept;
	void log_async_stats(double xr_fps,
		double real_fps,
		double gen_fps,
		std::uint64_t real_total,
		std::uint64_t gen_total) noexcept;

#if H2V_OPENXR_HEADERS_AVAILABLE
	void record_real_eye(std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		ID3D11Texture2D* final_color,
		const XrPosef& pose,
		const XrFovf& fov) noexcept;

	[[nodiscard]] bool generate_eye(std::uint32_t eye,
		const d3d11::device_snapshot& graphics,
		float step_fraction,
		ID3D11Texture2D*& out_texture,
		XrPosef& out_pose,
		XrFovf& out_fov) noexcept;
#endif
}
