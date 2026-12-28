#pragma once
#include "independent_fire_clock.hpp"
#include "weapon_holding.hpp"
#include "../controller_haptics.hpp"
#include "../controller_input.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>

namespace vr::gameplay::weapons::fire_selector
{
	enum class mode : int
	{
		native = 0,
		full_auto = 1,
		burst3 = 2,
		semi = 3
	};

	namespace detail
	{
		struct entry
		{
			weapon_identity id{};
			mode selected{mode::native};
			int native_mode{-1};
			bool selective{};
		};

		inline std::mutex mutex;
		inline std::array<entry, 32> entries{};
		inline std::array<std::uint64_t, 2> last_presses{};
		inline std::array<controller_input::clock::time_point, 2> last_tap_at{};
		inline std::array<bool, 2> tap_armed{};
		inline std::atomic<int> active_label_id{0}; // 0=none, 1=AUTO, 2=3-RD, 3=SEMI
		inline std::atomic<std::uint64_t> active_weapon_generation{0};
		inline std::atomic<std::uint32_t> active_weapon_token{0};
		inline std::atomic_bool cycle_requested{false};

		inline bool supports_selector(int native_mode) noexcept
		{
			return native_mode == 0 || (native_mode >= 2 && native_mode <= 4);
		}

		inline mode default_for(int native_mode) noexcept
		{
			if (native_mode == 0) return mode::full_auto;
			if (native_mode >= 2 && native_mode <= 4) return mode::burst3;
			return mode::semi;
		}

		inline mode next_mode(mode cur, int native_mode) noexcept
		{
			if (native_mode == 0)
			{
				switch (cur)
				{
				case mode::full_auto: return mode::burst3;
				case mode::burst3: return mode::semi;
				default: return mode::full_auto;
				}
			}
			if (native_mode >= 2 && native_mode <= 4)
				return cur == mode::burst3 ? mode::semi : mode::burst3;
			return mode::semi;
		}

		inline entry& find_or_alloc(weapon_identity id, int native_mode) noexcept
		{
			for (auto& e : entries)
				if (e.id == id)
				{
					e.native_mode = native_mode;
					e.selective = supports_selector(native_mode);
					if (e.selected == mode::native)
						e.selected = default_for(native_mode);
					return e;
				}
			for (auto& e : entries)
				if (!e.id)
				{
					e = {id, default_for(native_mode), native_mode, supports_selector(native_mode)};
					return e;
				}
			entries[0] = {id, default_for(native_mode), native_mode, supports_selector(native_mode)};
			return entries[0];
		}

		inline void publish_label(weapon_identity id, mode m, bool selective) noexcept
		{
			active_weapon_token.store(id.weapon, std::memory_order_relaxed);
			active_weapon_generation.store(id.generation, std::memory_order_relaxed);
			if (!selective)
			{
				active_label_id.store(0, std::memory_order_relaxed);
				return;
			}
			int label = 0;
			switch (m)
			{
			case mode::full_auto: label = 1; break;
			case mode::burst3: label = 2; break;
			case mode::semi: label = 3; break;
			default: label = 0; break;
			}
			active_label_id.store(label, std::memory_order_relaxed);
		}
	}

	inline void request_cycle() noexcept
	{
		detail::cycle_requested.store(true, std::memory_order_relaxed);
	}

	inline void update_and_apply(weapon_identity id, const hold& owner,
		const controller_input::frame& input, controller_input::clock::time_point now,
		independent_fire::timing& t) noexcept
	{
		if (!id || !owner.can_fire()) return;
		const int native_mode = t.mode;
		const bool selective = detail::supports_selector(native_mode);
		if (!selective)
		{
			detail::publish_label(id, mode::native, false);
			return;
		}

		bool do_cycle = detail::cycle_requested.exchange(false, std::memory_order_relaxed);

		// VR double-tap on the firing hand's primary face button (A right / X left) within 400 ms
		const int h = static_cast<int>(owner.rear);
		if (h >= 0 && h < 2 && input.focused && input.grip[h].valid)
		{
			const auto& btn = input.primary[h];
			if (btn.active)
			{
				if (btn.presses < detail::last_presses[h])
				{
					detail::last_presses[h] = btn.presses;
					detail::tap_armed[h] = false;
				}
				const bool fresh_press = (btn.presses > detail::last_presses[h]) && btn.down;
				detail::last_presses[h] = btn.presses;
				if (fresh_press)
				{
					const auto elapsed = now - detail::last_tap_at[h];
					if (detail::tap_armed[h] && elapsed > std::chrono::milliseconds(40) &&
					    elapsed <= std::chrono::milliseconds(400))
					{
						do_cycle = true;
						detail::tap_armed[h] = false;
					}
					else
					{
						detail::tap_armed[h] = true;
						detail::last_tap_at[h] = now;
					}
				}
			}
			else
			{
				detail::tap_armed[h] = false;
			}
		}

		mode chosen{};
		{
			const std::lock_guard lock(detail::mutex);
			auto& e = detail::find_or_alloc(id, native_mode);
			if (do_cycle)
				e.selected = detail::next_mode(e.selected, native_mode);
			chosen = e.selected;
		}

		if (do_cycle && h >= 0 && h < 2)
		{
			controller_haptics::pulse p{};
			p.seconds = (chosen == mode::full_auto) ? 0.045f : (chosen == mode::burst3 ? 0.032f : 0.022f);
			p.frequency = (chosen == mode::full_auto) ? 180.f : (chosen == mode::burst3 ? 220.f : 260.f);
			p.amplitude = 0.55f;
			p.reference = input.reference_generation;
			p.at = now;
			controller_haptics::request(h, p);
		}

		detail::publish_label(id, chosen, true);

		switch (chosen)
		{
		case mode::full_auto:
			t.mode = 0;
			t.burst_pause = 0;
			break;
		case mode::burst3:
			t.mode = 3;
			if (t.burst_pause == 0) t.burst_pause = 180;
			break;
		case mode::semi:
			t.mode = 1;
			t.burst_pause = 0;
			break;
		default:
			break;
		}
	}

	inline int current_label_id() noexcept
	{
		return detail::active_label_id.load(std::memory_order_relaxed);
	}

	inline const char* current_label() noexcept
	{
		switch (current_label_id())
		{
		case 1: return "AUTO";
		case 2: return "3-RD";
		case 3: return "SEMI";
		default: return "";
		}
	}

	inline void clear() noexcept
	{
		const std::lock_guard lock(detail::mutex);
		detail::entries = {};
		detail::last_presses = {};
		detail::tap_armed = {};
		detail::active_label_id.store(0, std::memory_order_relaxed);
		detail::cycle_requested.store(false, std::memory_order_relaxed);
	}
}
