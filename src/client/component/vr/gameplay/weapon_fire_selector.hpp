#pragma once
#include "independent_fire_clock.hpp"
#include "native_weapon_family.hpp"
#include "weapon_holding.hpp"
#include "../controller_haptics.hpp"
#include "../controller_input.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string_view>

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
		inline constexpr unsigned bit_semi = 1u;
		inline constexpr unsigned bit_burst3 = 2u;
		inline constexpr unsigned bit_auto = 4u;

		struct entry
		{
			weapon_identity id{};
			mode selected{mode::native};
			int native_mode{-1};
			unsigned mask{};
		};

		struct haptic_burst
		{
			int hand{-1};
			int remaining{};
			controller_input::clock::time_point next_at{};
			std::uint64_t reference{};
			std::chrono::milliseconds interval{85};
			float freq{220.f};
			float dur{0.028f};
			float amp{0.68f};
		};

		inline std::mutex mutex;
		inline std::array<entry, 32> entries{};
		inline haptic_burst pending_haptics{};
		inline std::array<std::uint64_t, 2> last_presses{};
		inline std::array<controller_input::clock::time_point, 2> last_tap_at{};
		inline std::array<bool, 2> tap_armed{};
		inline std::atomic<int> active_label_id{0}; // 0=none, 1=AUTO, 2=3-RD, 3=SEMI
		inline std::atomic<std::uint64_t> active_weapon_generation{0};
		inline std::atomic<std::uint32_t> active_weapon_token{0};
		inline std::atomic<std::uint64_t> switched_ms{0};
		inline std::atomic<int> switched_hand{-1};
		inline std::atomic_bool cycle_requested{false};

		inline unsigned supported_mask(std::string_view name, int native_mode) noexcept
		{
			if (native_mode == 1)
				return 0u;
			if (native_mode >= 2 && native_mode <= 4)
				return bit_burst3 | bit_semi;
			if (native_mode == 0)
			{
				if (native_weapon_family(name, "mp5") ||
				    native_weapon_family(name, "g36c") ||
				    native_weapon_family(name, "kriss"))
					return bit_auto | bit_burst3 | bit_semi;
				return bit_auto | bit_semi;
			}
			return 0u;
		}

		inline bool mask_has(unsigned mask, mode m) noexcept
		{
			switch (m)
			{
			case mode::full_auto: return (mask & bit_auto) != 0u;
			case mode::burst3: return (mask & bit_burst3) != 0u;
			case mode::semi: return (mask & bit_semi) != 0u;
			default: return false;
			}
		}

		inline mode default_for(int native_mode, unsigned mask) noexcept
		{
			if (native_mode == 0 && (mask & bit_auto)) return mode::full_auto;
			if (native_mode >= 2 && native_mode <= 4 && (mask & bit_burst3)) return mode::burst3;
			if (mask & bit_auto) return mode::full_auto;
			if (mask & bit_burst3) return mode::burst3;
			return mode::semi;
		}

		inline mode next_mode(mode cur, unsigned mask) noexcept
		{
			constexpr std::array<mode, 3> order{mode::full_auto, mode::burst3, mode::semi};
			std::size_t idx = 0;
			for (std::size_t i = 0; i < order.size(); ++i)
			{
				if (order[i] == cur)
				{
					idx = i;
					break;
				}
			}
			for (std::size_t step = 1; step <= order.size(); ++step)
			{
				const mode cand = order[(idx + step) % order.size()];
				if (mask_has(mask, cand))
					return cand;
			}
			return cur;
		}

		inline entry& find_or_alloc(weapon_identity id, int native_mode, unsigned mask) noexcept
		{
			for (auto& e : entries)
				if (e.id == id)
				{
					e.native_mode = native_mode;
					e.mask = mask;
					if (e.selected == mode::native || !mask_has(mask, e.selected))
						e.selected = default_for(native_mode, mask);
					return e;
				}
			for (auto& e : entries)
				if (!e.id)
				{
					e = {id, default_for(native_mode, mask), native_mode, mask};
					return e;
				}
			entries[0] = {id, default_for(native_mode, mask), native_mode, mask};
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
		independent_fire::timing& t, std::string_view weapon_name = {}) noexcept
	{
		if (!id || !owner.can_fire()) return;
		const int native_mode = t.mode;
		const unsigned mask = detail::supported_mask(weapon_name, native_mode);
		if (mask == 0u)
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
		int pulse_hand = -1;
		controller_haptics::pulse emit{};
		bool should_emit = false;
		{
			const std::lock_guard lock(detail::mutex);
			auto& e = detail::find_or_alloc(id, native_mode, mask);
			if (do_cycle)
			{
				e.selected = detail::next_mode(e.selected, mask);
				if (h >= 0 && h < 2)
				{
					auto& b = detail::pending_haptics;
					b.hand = h;
					b.next_at = now;
					b.reference = input.reference_generation;
					if (e.selected == mode::semi)
					{
						b.remaining = 1;
						b.dur = 0.018f;
						b.freq = 280.f;
						b.amp = 0.72f;
						b.interval = std::chrono::milliseconds(140);
					}
					else if (e.selected == mode::burst3)
					{
						b.remaining = 3;
						b.dur = 0.018f;
						b.freq = 260.f;
						b.amp = 0.72f;
						b.interval = std::chrono::milliseconds(140);
					}
					else
					{
						b.remaining = 4;
						b.dur = 0.016f;
						b.freq = 220.f;
						b.amp = 0.76f;
						b.interval = std::chrono::milliseconds(125);
					}
					detail::switched_ms.store(GetTickCount64(), std::memory_order_relaxed);
					detail::switched_hand.store(h, std::memory_order_relaxed);
				}
			}
			chosen = e.selected;

			auto& b = detail::pending_haptics;
			if (b.remaining > 0 && b.hand >= 0 && b.hand < 2 && now >= b.next_at)
			{
				pulse_hand = b.hand;
				emit.seconds = b.dur;
				emit.frequency = b.freq;
				emit.amplitude = b.amp;
				emit.reference = b.reference;
				emit.at = now;
				should_emit = true;
				--b.remaining;
				b.next_at = now + b.interval;
			}
		}

		if (should_emit)
			controller_haptics::request(pulse_hand, emit);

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

	inline std::uint64_t last_switched_ms() noexcept
	{
		return detail::switched_ms.load(std::memory_order_relaxed);
	}

	inline int last_switched_hand() noexcept
	{
		return detail::switched_hand.load(std::memory_order_relaxed);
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
		detail::pending_haptics = {};
		detail::last_presses = {};
		detail::tap_armed = {};
		detail::active_label_id.store(0, std::memory_order_relaxed);
		detail::switched_ms.store(0, std::memory_order_relaxed);
		detail::switched_hand.store(-1, std::memory_order_relaxed);
		detail::cycle_requested.store(false, std::memory_order_relaxed);
	}
}
