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
		inline std::mutex gaze_mutex;
		inline gaze_sample current_gaze{};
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
			detail::eye_gaze_active.load(std::memory_order_relaxed)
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
		const std::lock_guard lock(detail::gaze_mutex);
		detail::current_gaze = {};
	}
}
