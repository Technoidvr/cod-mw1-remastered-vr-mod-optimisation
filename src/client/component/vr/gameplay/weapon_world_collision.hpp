#pragma once
#include "weapon_holding.hpp"
#include "hands/pose_solver.hpp"
#include "../controller_haptics.hpp"
#include "component/scheduler.hpp"
#include "game/dvars.hpp"
#include "game/game.hpp"
#include "game/scripting/execution.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <span>

namespace vr::gameplay::weapons::world_collision
{
	namespace detail
	{
		// Verified MWR PM trace dispatcher from npc_collision.cpp (H2 equivalent: 0x14068F210).
		constexpr std::uintptr_t native_trace_address = 0x1404a0c00;
		using native_trace_fn = void(*)(unsigned char, game::trace_t*, const float*, const float*,
			const game::Bounds*, unsigned short, int, const game::playerState_s*);

		struct probe_state
		{
			bool valid{};
			weapon_identity id{};
			std::uint64_t reference{};
			std::array<float, 3> start{};
			std::array<float, 3> end{};
			float units{39.37f};
			int rear_hand{-1};
			int support_hand{-1};
			std::chrono::steady_clock::time_point at{};
		};

		struct hand_probe_state
		{
			std::array<std::array<float, 3>, 2> pos{};
			std::array<bool, 2> valid{};
			float units{39.37f};
			std::uint64_t reference{};
			std::chrono::steady_clock::time_point at{};
		};

		struct offset_state
		{
			weapon_identity id{};
			std::uint64_t reference{};
			std::array<float, 3> offset{};
			bool colliding{};
		};

		inline game::dvar_t* enabled_dvar{};
		inline std::atomic_bool alive{false};
		inline std::mutex probe_mutex;
		inline probe_state probe{};
		inline std::mutex hands_mutex;
		inline hand_probe_state hands_probe{};
		inline std::mutex offset_mutex;
		inline offset_state current{};
		inline std::chrono::steady_clock::time_point last_tick{};
		inline std::chrono::steady_clock::time_point last_haptic{};
		inline bool was_colliding{};

		inline std::array<float, 3> prev_weapon_end{};
		inline bool prev_weapon_valid{};
		inline std::array<float, 3> prev_player_origin{};
		inline bool prev_player_valid{};
		inline std::chrono::steady_clock::time_point last_weapon_jolt{};
		inline std::chrono::steady_clock::time_point last_glass_break{};

		inline std::array<std::array<float, 3>, 2> prev_hand_pos{};
		inline std::array<bool, 2> prev_hand_valid{};
		inline std::array<bool, 2> was_hand_colliding{};
		inline std::array<std::chrono::steady_clock::time_point, 2> last_hand_jolt{};
		inline std::array<std::chrono::steady_clock::time_point, 2> last_hand_haptic{};

		inline bool is_glass_hit(const game::trace_t& tr) noexcept
		{
			return ((tr.surfaceFlags & 0x01F00000) == 0x00900000) || (tr.hitType == 4);
		}

		inline bool script_world_ready() noexcept
		{
			if (!game::CL_IsCgameInitialized() || !game::g_entities[0].client || *game::keyCatchers)
				return false;
			const auto* paused = game::Dvar_FindVar("cl_paused");
			return !paused || !paused->current.integer;
		}

		inline void shatter_glass_at(const std::array<float, 3>& pos) noexcept
		{
			try
			{
				scripting::call("glassradiusdamage", {
					scripting::vector{pos[0], pos[1], pos[2]}, 12.0f, 100.0f, 60.0f});
			}
			catch (...)
			{
			}
		}

		inline float prop_impulse_magnitude(float speed_mps) noexcept
		{
			if (speed_mps < 0.25f) return 0.f;
			if (speed_mps <= 1.6f)
				return 0.025f + (speed_mps - 0.25f) * (0.070f / 1.35f);
			return std::min(0.095f + (speed_mps - 1.6f) * 0.10f, 0.34f);
		}

		inline void jolt_props_at(const std::array<float, 3>& pos, float outer_r, float inner_r,
			const std::array<float, 3>& force) noexcept
		{
			try
			{
				scripting::call("physicsjolt", {
					scripting::vector{pos[0], pos[1], pos[2]}, outer_r, inner_r,
					scripting::vector{force[0], force[1], force[2]}});
			}
			catch (...)
			{
			}
		}

		inline void pulse_hand(int h, float seconds, float freq, float amp, std::uint64_t ref) noexcept
		{
			if (h < 0 || h >= 2) return;
			controller_haptics::pulse bump{};
			bump.seconds = seconds;
			bump.frequency = freq;
			bump.amplitude = amp;
			bump.reference = ref;
			bump.at = controller_input::clock::now();
			controller_haptics::request(h, bump);
		}

		inline void tick() noexcept
		{
			if (!alive.load(std::memory_order_relaxed)) return;
			const auto* ps = reinterpret_cast<const game::playerState_s*>(game::g_entities[0].client);
			if (!enabled_dvar || !enabled_dvar->current.enabled ||
			    !game::CL_IsCgameInitialized() || !ps)
			{
				const std::lock_guard lock(offset_mutex);
				current.offset = {};
				current.colliding = false;
				was_colliding = false;
				prev_weapon_valid = false;
				prev_player_valid = false;
				prev_hand_valid = {};
				was_hand_colliding = {};
				return;
			}

			const auto now = std::chrono::steady_clock::now();
			const float dt = (last_tick.time_since_epoch().count() != 0 && now > last_tick)
				? std::clamp(std::chrono::duration<float>(now - last_tick).count(), 0.002f, 0.05f)
				: 0.011f;
			last_tick = now;
			const bool world_ok = script_world_ready();

			std::array<float, 3> player_vel{};
			const std::array<float, 3> cur_player_origin{
				game::g_entities[0].origin[0],
				game::g_entities[0].origin[1],
				game::g_entities[0].origin[2]
			};
			if (prev_player_valid)
			{
				const float pv_x = (cur_player_origin[0] - prev_player_origin[0]) / dt;
				const float pv_y = (cur_player_origin[1] - prev_player_origin[1]) / dt;
				const float pv_z = (cur_player_origin[2] - prev_player_origin[2]) / dt;
				if (std::isfinite(pv_x) && std::isfinite(pv_y) && std::isfinite(pv_z))
					player_vel = {pv_x, pv_y, pv_z};
			}
			prev_player_origin = cur_player_origin;
			prev_player_valid = true;

			probe_state p{};
			{
				const std::lock_guard lock(probe_mutex);
				p = probe;
			}
			const bool fresh = p.valid && p.id && p.units > 0.f && std::isfinite(p.units) &&
				now >= p.at && (now - p.at) <= std::chrono::milliseconds(150);

			std::array<float, 3> target{};
			bool hit_now = false;
			if (fresh)
			{
				std::array<float, 3> w_vel{};
				float w_speed_mps = 0.f;
				bool same_weapon = false;
				{
					const std::lock_guard lock(offset_mutex);
					same_weapon = (current.id == p.id && current.reference == p.reference);
				}
				if (prev_weapon_valid && same_weapon)
				{
					w_vel = {
						(p.end[0] - prev_weapon_end[0]) / dt - player_vel[0],
						(p.end[1] - prev_weapon_end[1]) / dt - player_vel[1],
						(p.end[2] - prev_weapon_end[2]) / dt - player_vel[2]
					};
					const float pv_mps = std::sqrt(player_vel[0]*player_vel[0] + player_vel[1]*player_vel[1] + player_vel[2]*player_vel[2]) / p.units;
					if (pv_mps > 20.0f)
					{
						w_vel = {
							(p.end[0] - prev_weapon_end[0]) / dt,
							(p.end[1] - prev_weapon_end[1]) / dt,
							(p.end[2] - prev_weapon_end[2]) / dt
						};
					}
					const float w_speed_u = std::sqrt(w_vel[0] * w_vel[0] + w_vel[1] * w_vel[1] + w_vel[2] * w_vel[2]);
					w_speed_mps = std::isfinite(w_speed_u) ? (w_speed_u / p.units) : 0.f;
					if (w_speed_mps > 12.0f)
					{
						w_vel = {};
						w_speed_mps = 0.f;
					}
				}
				prev_weapon_end = p.end;
				prev_weapon_valid = true;

				const float seg_x = p.end[0] - p.start[0];
				const float seg_y = p.end[1] - p.start[1];
				const float seg_z = p.end[2] - p.start[2];
				const float seg_len = std::sqrt(seg_x * seg_x + seg_y * seg_y + seg_z * seg_z);
				if (std::isfinite(seg_len) && seg_len > 0.02f * p.units && seg_len < 3.0f * p.units)
				{
					game::Bounds bounds{};
					const float r = 0.028f * p.units;
					bounds.halfSize[0] = r;
					bounds.halfSize[1] = r;
					bounds.halfSize[2] = r;
					game::trace_t tr{};
					reinterpret_cast<native_trace_fn>(native_trace_address)(
						static_cast<unsigned char>(1), &tr, p.start.data(), p.end.data(),
						&bounds, static_cast<unsigned short>(0), 0x280e831, ps);
					if (std::isfinite(tr.fraction) && tr.fraction >= 0.f && tr.fraction < 0.995f && !tr.allsolid)
					{
						const float inv_len = 1.f / seg_len;
						const float dir_x = seg_x * inv_len, dir_y = seg_y * inv_len, dir_z = seg_z * inv_len;
						const std::array<float, 3> hit_pos{
							p.start[0] + seg_x * tr.fraction,
							p.start[1] + seg_y * tr.fraction,
							p.start[2] + seg_z * tr.fraction
						};
						if (world_ok && is_glass_hit(tr))
						{
							if ((now - last_glass_break) >= std::chrono::milliseconds(120))
							{
								last_glass_break = now;
								shatter_glass_at(hit_pos);
								pulse_hand(p.rear_hand, 0.030f, 240.f, 0.55f, p.reference);
								if (p.support_hand != p.rear_hand)
									pulse_hand(p.support_hand, 0.030f, 240.f, 0.55f, p.reference);
							}
						}
						else
						{
							const float pen = std::min((1.f - tr.fraction) * seg_len + 0.014f * p.units, 0.38f * p.units);
							const float n2 = tr.normal[0] * tr.normal[0] + tr.normal[1] * tr.normal[1] + tr.normal[2] * tr.normal[2];
							const bool valid_normal = std::isfinite(n2) && n2 > 0.5f && n2 < 1.5f;
							if (valid_normal)
							{
								const float push_back = pen * 0.70f;
								const float push_n = pen * 0.30f * 0.5f;
								target = {
									-dir_x * push_back + tr.normal[0] * push_n,
									-dir_y * push_back + tr.normal[1] * push_n,
									-dir_z * push_back + tr.normal[2] * push_n
								};
							}
							else
							{
								target = {-dir_x * pen, -dir_y * pen, -dir_z * pen};
							}
							hit_now = true;

							if (world_ok && (tr.hitType == 2 || tr.hitType == 3 || w_speed_mps >= 0.25f) &&
								(now - last_weapon_jolt) >= std::chrono::milliseconds(90))
							{
								float imp_x = dir_x, imp_y = dir_y, imp_z = dir_z;
								if (w_speed_mps >= 0.25f)
								{
									const float inv_w = 1.f / (w_speed_mps * p.units);
									imp_x = w_vel[0] * inv_w;
									imp_y = w_vel[1] * inv_w;
									imp_z = w_vel[2] * inv_w;
								}
								const float mag = (tr.hitType == 2 || tr.hitType == 3)
									? std::max(0.04f, prop_impulse_magnitude(w_speed_mps))
									: prop_impulse_magnitude(w_speed_mps);
								if (mag > 0.f)
								{
									last_weapon_jolt = now;
									jolt_props_at(hit_pos, 6.0f, 2.5f, {imp_x * mag, imp_y * mag, imp_z * mag});
								}
							}
						}
					}
				}

				if (world_ok && w_speed_mps >= 0.45f && w_speed_mps <= 12.0f &&
					(now - last_weapon_jolt) >= std::chrono::milliseconds(75))
				{
					const float inv_w = 1.f / (w_speed_mps * p.units);
					const float mag = prop_impulse_magnitude(w_speed_mps) * 0.85f;
					if (mag > 0.f)
					{
						last_weapon_jolt = now;
						jolt_props_at(p.end, 5.5f, 2.0f,
							{w_vel[0] * inv_w * mag, w_vel[1] * inv_w * mag, w_vel[2] * inv_w * mag});
					}
				}
			}
			else
			{
				prev_weapon_valid = false;
			}

			if (hit_now && !was_colliding && (now - last_haptic) >= std::chrono::milliseconds(140))
			{
				last_haptic = now;
				pulse_hand(p.rear_hand, 0.018f, 160.f, 0.34f, p.reference);
				if (p.support_hand != p.rear_hand)
					pulse_hand(p.support_hand, 0.018f, 160.f, 0.34f, p.reference);
			}
			was_colliding = hit_now;

			const float tau = hit_now ? 0.012f : 0.055f;
			const float alpha = 1.f - std::exp(-dt / tau);
			{
				const std::lock_guard lock(offset_mutex);
				if (!fresh || current.id != p.id || current.reference != p.reference)
				{
					current.id = p.id;
					current.reference = p.reference;
					current.offset = fresh ? target : std::array<float, 3>{};
					current.colliding = hit_now;
				}
				else
				{
					for (int i = 0; i < 3; ++i)
						current.offset[i] += (target[i] - current.offset[i]) * alpha;
					current.colliding = hit_now;
				}
			}

			// Hand physics interactions (glass shatter + movable prop impulses + tactile bump).
			hand_probe_state hp{};
			{
				const std::lock_guard lock(hands_mutex);
				hp = hands_probe;
			}
			const bool hands_fresh = hp.units > 0.f && std::isfinite(hp.units) &&
				now >= hp.at && (now - hp.at) <= std::chrono::milliseconds(150);

			for (int h = 0; h < 2; ++h)
			{
				if (!hands_fresh || !hp.valid[h])
				{
					prev_hand_valid[h] = false;
					was_hand_colliding[h] = false;
					continue;
				}
				if (!prev_hand_valid[h])
				{
					prev_hand_pos[h] = hp.pos[h];
					prev_hand_valid[h] = true;
					continue;
				}
				const std::array<float, 3> prev_p = prev_hand_pos[h];
				prev_hand_pos[h] = hp.pos[h];

				const float h_seg_x = hp.pos[h][0] - prev_p[0];
				const float h_seg_y = hp.pos[h][1] - prev_p[1];
				const float h_seg_z = hp.pos[h][2] - prev_p[2];
				const float h_len = std::sqrt(h_seg_x * h_seg_x + h_seg_y * h_seg_y + h_seg_z * h_seg_z);
				if (!std::isfinite(h_len)) continue;
				const float pv_mps = std::sqrt(player_vel[0]*player_vel[0] + player_vel[1]*player_vel[1] + player_vel[2]*player_vel[2]) / hp.units;
				const float rel_dx = (pv_mps <= 20.0f) ? (h_seg_x - player_vel[0] * dt) : h_seg_x;
				const float rel_dy = (pv_mps <= 20.0f) ? (h_seg_y - player_vel[1] * dt) : h_seg_y;
				const float rel_dz = (pv_mps <= 20.0f) ? (h_seg_z - player_vel[2] * dt) : h_seg_z;
				const float rel_len = std::sqrt(rel_dx * rel_dx + rel_dy * rel_dy + rel_dz * rel_dz);
				const float h_speed_mps = std::isfinite(rel_len) ? ((rel_len / dt) / hp.units) : 0.f;
				if (h_speed_mps > 12.0f) continue;

				if (h_len > 0.004f * hp.units && h_len < 1.5f * hp.units)
				{
					game::Bounds hbounds{};
					const float hr = 0.032f * hp.units;
					hbounds.halfSize[0] = hr;
					hbounds.halfSize[1] = hr;
					hbounds.halfSize[2] = hr;
					game::trace_t htr{};
					reinterpret_cast<native_trace_fn>(native_trace_address)(
						static_cast<unsigned char>(1), &htr, prev_p.data(), hp.pos[h].data(),
						&hbounds, static_cast<unsigned short>(0), 0x280e831, ps);
					const bool hand_hit = std::isfinite(htr.fraction) && htr.fraction >= 0.f &&
						htr.fraction < 0.995f && !htr.allsolid;
					const bool hand_glass = hand_hit && is_glass_hit(htr);
					if (hand_hit)
					{
						const std::array<float, 3> h_hit_pos{
							prev_p[0] + h_seg_x * htr.fraction,
							prev_p[1] + h_seg_y * htr.fraction,
							prev_p[2] + h_seg_z * htr.fraction
						};
						if (world_ok && hand_glass)
						{
							if ((now - last_glass_break) >= std::chrono::milliseconds(120))
							{
								last_glass_break = now;
								shatter_glass_at(h_hit_pos);
								pulse_hand(h, 0.030f, 240.f, 0.55f, hp.reference);
							}
						}
						else if (!was_hand_colliding[h] && (now - last_hand_haptic[h]) >= std::chrono::milliseconds(150))
						{
							last_hand_haptic[h] = now;
							pulse_hand(h, 0.015f, 150.f, 0.25f, hp.reference);
						}
					}
					was_hand_colliding[h] = hand_hit && !hand_glass;
				}

				if (world_ok && h_speed_mps >= 0.40f && rel_len > 1e-4f &&
					(now - last_hand_jolt[h]) >= std::chrono::milliseconds(75))
				{
					const float inv_h = 1.f / rel_len;
					const float mag = prop_impulse_magnitude(h_speed_mps) * 0.80f;
					if (mag > 0.f)
					{
						last_hand_jolt[h] = now;
						jolt_props_at(hp.pos[h], 5.0f, 2.0f,
							{rel_dx * inv_h * mag, rel_dy * inv_h * mag, rel_dz * inv_h * mag});
					}
				}
			}
		}
	}

	inline void start()
	{
		if (detail::alive.exchange(true)) return;
		detail::enabled_dvar = dvars::register_bool("vr_weaponCollision", true, game::DVAR_FLAG_SAVED,
			"Prevent held VR weapons from clipping through solid walls and surfaces");
		scheduler::loop(detail::tick, scheduler::pipeline::server, std::chrono::milliseconds(11));
	}

	inline void stop() noexcept
	{
		detail::alive.store(false);
		{
			const std::lock_guard lock(detail::offset_mutex);
			detail::current = {};
		}
		{
			const std::lock_guard lock(detail::hands_mutex);
			detail::hands_probe = {};
		}
		detail::prev_weapon_valid = false;
		detail::prev_hand_valid = {};
		detail::was_hand_colliding = {};
	}

	inline void publish_probe(weapon_identity id, const std::array<float, 3>& start_world,
		const std::array<float, 3>& end_world, float units_per_meter,
		int rear_hand, int support_hand, std::uint64_t reference) noexcept
	{
		if (!detail::alive.load(std::memory_order_relaxed)) return;
		const std::lock_guard lock(detail::probe_mutex);
		detail::probe = {true, id, reference, start_world, end_world, units_per_meter,
			rear_hand, support_hand, std::chrono::steady_clock::now()};
	}

	inline void publish_hands(const std::array<std::array<float, 3>, 2>& pos_world,
		const std::array<bool, 2>& valid, float units_per_meter, std::uint64_t reference) noexcept
	{
		if (!detail::alive.load(std::memory_order_relaxed)) return;
		const std::lock_guard lock(detail::hands_mutex);
		detail::hands_probe = {pos_world, valid, units_per_meter, reference, std::chrono::steady_clock::now()};
	}

	inline void apply_to_pose(const hands::rig& r, std::span<hands::bone> solved,
		int rear_hand, int support_hand, weapon_identity id, std::uint64_t reference) noexcept
	{
		if (!detail::alive.load(std::memory_order_relaxed) ||
		    !detail::enabled_dvar || !detail::enabled_dvar->current.enabled ||
		    rear_hand < 0 || rear_hand >= 2)
			return;
		std::array<float, 3> off{};
		{
			const std::lock_guard lock(detail::offset_mutex);
			if (detail::current.id != id || detail::current.reference != reference) return;
			off = detail::current.offset;
		}
		if (off[0] * off[0] + off[1] * off[1] + off[2] * off[2] < 1e-8f) return;
		const hands::vec delta{off[0], off[1], off[2]};
		const int rear_wrist = r.arms[rear_hand].wrist;
		const int sup_wrist = (support_hand >= 0 && support_hand < 2) ? r.arms[support_hand].wrist : -1;
		for (int i = 0; i < r.count; ++i)
		{
			if (r.weapon_bones[i] || hands::descendant(i, rear_wrist, r) ||
			    (sup_wrist >= 0 && hands::descendant(i, sup_wrist, r)))
				solved[i].position = hands::add(solved[i].position, delta);
		}
	}
}
