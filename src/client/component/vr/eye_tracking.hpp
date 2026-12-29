#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace vr::eye_tracking
{
	struct capabilities
	{
		bool eye_gaze_ext{};
		bool quad_views_ext{};
		bool fb_foveation_ext{};
		bool eye_gaze_active{};
		bool quad_views_active{};
		std::uint32_t peripheral_width{};
		std::uint32_t peripheral_height{};
		std::uint32_t focus_width{};
		std::uint32_t focus_height{};
	};

	struct gaze_sample
	{
		bool valid{};
		std::array<float, 3> direction{0.f, 0.f, -1.f};
		std::array<float, 2> ndc{0.f, 0.f};
		std::uint64_t updated_ms{};
	};

	namespace detail
	{
		inline std::atomic_bool eye_gaze_ext{false};
		inline std::atomic_bool quad_views_ext{false};
		inline std::atomic_bool fb_foveation_ext{false};
		inline std::atomic_bool eye_gaze_active{false};
		inline std::atomic_bool quad_views_enabled{true};
		inline std::atomic_bool quad_views_active{false};
		inline std::atomic_uint32_t periph_w{0};
		inline std::atomic_uint32_t periph_h{0};
		inline std::atomic_uint32_t focus_w{0};
		inline std::atomic_uint32_t focus_h{0};
		inline std::mutex gaze_mutex;
		inline gaze_sample current_gaze{};
	}

	inline void set_quad_views_enabled(const bool enabled) noexcept
	{
		detail::quad_views_enabled.store(enabled, std::memory_order_relaxed);
	}

	[[nodiscard]] inline bool quad_views_enabled() noexcept
	{
		return detail::quad_views_enabled.load(std::memory_order_relaxed);
	}

	inline void set_quad_views_runtime_state(
		const bool active,
		const std::uint32_t pw,
		const std::uint32_t ph,
		const std::uint32_t fw,
		const std::uint32_t fh) noexcept
	{
		detail::quad_views_active.store(active, std::memory_order_relaxed);
		detail::periph_w.store(pw, std::memory_order_relaxed);
		detail::periph_h.store(ph, std::memory_order_relaxed);
		detail::focus_w.store(fw, std::memory_order_relaxed);
		detail::focus_h.store(fh, std::memory_order_relaxed);
	}

	inline void set_capabilities(const capabilities& caps) noexcept
	{
		detail::eye_gaze_ext.store(caps.eye_gaze_ext, std::memory_order_relaxed);
		detail::quad_views_ext.store(caps.quad_views_ext, std::memory_order_relaxed);
		detail::fb_foveation_ext.store(caps.fb_foveation_ext, std::memory_order_relaxed);
		detail::eye_gaze_active.store(caps.eye_gaze_active, std::memory_order_relaxed);
	}

	[[nodiscard]] inline capabilities get_capabilities() noexcept
	{
		return {
			detail::eye_gaze_ext.load(std::memory_order_relaxed),
			detail::quad_views_ext.load(std::memory_order_relaxed),
			detail::fb_foveation_ext.load(std::memory_order_relaxed),
			detail::eye_gaze_active.load(std::memory_order_relaxed),
			detail::quad_views_active.load(std::memory_order_relaxed),
			detail::periph_w.load(std::memory_order_relaxed),
			detail::periph_h.load(std::memory_order_relaxed),
			detail::focus_w.load(std::memory_order_relaxed),
			detail::focus_h.load(std::memory_order_relaxed)
		};
	}

	inline void publish_gaze(const gaze_sample& sample) noexcept
	{
		const std::lock_guard lock(detail::gaze_mutex);
		detail::current_gaze = sample;
		detail::eye_gaze_active.store(sample.valid, std::memory_order_relaxed);
	}

	[[nodiscard]] inline gaze_sample latest_gaze() noexcept
	{
		const std::lock_guard lock(detail::gaze_mutex);
		return detail::current_gaze;
	}

	inline void clear() noexcept
	{
		detail::eye_gaze_ext.store(false, std::memory_order_relaxed);
		detail::quad_views_ext.store(false, std::memory_order_relaxed);
		detail::fb_foveation_ext.store(false, std::memory_order_relaxed);
		detail::eye_gaze_active.store(false, std::memory_order_relaxed);
		detail::quad_views_active.store(false, std::memory_order_relaxed);
		detail::periph_w.store(0, std::memory_order_relaxed);
		detail::periph_h.store(0, std::memory_order_relaxed);
		detail::focus_w.store(0, std::memory_order_relaxed);
		detail::focus_h.store(0, std::memory_order_relaxed);
		const std::lock_guard lock(detail::gaze_mutex);
		detail::current_gaze = {};
	}
}
