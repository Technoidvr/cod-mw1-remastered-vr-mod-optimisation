#pragma once

#include "input_observation.hpp"
#include <atomic>

namespace vr::hud_controller
{
	enum class family : int
	{
		generic_touch = 0,
		quest3 = 1,
		pico = 2,
		steam_frame = 3,
		index = 4,
		vive = 5,
	};

	// Presentation-only identity. Runtime owners publish it; HUD code never
	// calls a runtime or changes gameplay input. Unknown/mixed pairs stay native.
	inline std::atomic_bool openvr_knuckles{}, openxr_knuckles{};
	inline std::atomic<int> openvr_family{0}, openxr_family{0};
	inline void set_family(controller_input::input_backend backend, family value) noexcept
	{
		const int raw = static_cast<int>(value);
		const bool is_index = (value == family::index);
		if (backend == controller_input::input_backend::openvr)
		{
			openvr_family.store(raw);
			openvr_knuckles.store(is_index);
		}
		else if (backend == controller_input::input_backend::openxr)
		{
			openxr_family.store(raw);
			openxr_knuckles.store(is_index);
		}
	}
	inline family active_family(controller_input::input_backend backend) noexcept
	{
		if (backend == controller_input::input_backend::openvr)
			return static_cast<family>(openvr_family.load());
		if (backend == controller_input::input_backend::openxr)
			return static_cast<family>(openxr_family.load());
		return family::generic_touch;
	}
	inline family current_family() noexcept
	{
		if (const int xr = openxr_family.load(); xr != 0)
			return static_cast<family>(xr);
		if (const int ovr = openvr_family.load(); ovr != 0)
			return static_cast<family>(ovr);
		return family::generic_touch;
	}
	inline void set_knuckles(controller_input::input_backend backend, bool value) noexcept
	{
		if (backend == controller_input::input_backend::openvr)
		{
			openvr_knuckles.store(value);
			if (value) openvr_family.store(static_cast<int>(family::index));
		}
		else if (backend == controller_input::input_backend::openxr)
		{
			openxr_knuckles.store(value);
			if (value) openxr_family.store(static_cast<int>(family::index));
		}
	}
	inline bool knuckles(controller_input::input_backend backend) noexcept
	{
		if (backend == controller_input::input_backend::openvr) return openvr_knuckles.load();
		if (backend == controller_input::input_backend::openxr) return openxr_knuckles.load();
		return false;
	}
}
