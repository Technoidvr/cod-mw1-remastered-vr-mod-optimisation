#pragma once
#include "weapon_holding.hpp"
#include "weapon_recoil_tuning.hpp"
#include "controller_stance.hpp"
#include "hands/pose_solver.hpp"
#include "../controller_input.hpp"
#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>

namespace vr::gameplay::weapons::recoil
{
	using clock = controller_input::clock;
	enum class penalty_mode { all, long_weapons, off };
	inline constexpr float one_hand_multiplier = 4.f;
	inline constexpr float base_strength = 3.f;
	inline constexpr float max_climb_degrees = 55.f;
	inline constexpr float recovery_seconds = .22f;
	inline constexpr float natural_one_hand_multiplier = 2.4f;
	inline constexpr float natural_max_climb_degrees = 30.f;
	inline constexpr float natural_max_yaw_degrees = 7.f;
	inline constexpr float natural_max_roll_degrees = 10.f;
	inline constexpr float natural_max_kick_back_meters = 0.058f;
	inline constexpr float natural_attack_seconds = 0.008f;
	inline constexpr float natural_pitch_recovery_seconds = 0.28f;
	inline constexpr float natural_kick_recovery_seconds = 0.145f;
	// Native BG_WeaponFireRecoil adds these pitch values to angular velocity.
	// Map a 50 ms kick impulse to the VR pose, then use the time-based recovery.
	inline constexpr float native_impulse_seconds = .05f;
	struct sample
	{
		float pitch_degrees{};
		float yaw_degrees{};
		float roll_degrees{};
		float kick_back_meters{};
		bool active() const noexcept
		{
			return std::abs(pitch_degrees) > 1e-4f || std::abs(yaw_degrees) > 1e-4f ||
			       std::abs(roll_degrees) > 1e-4f || kick_back_meters > 1e-5f;
		}
	};
	inline float signed_hash(std::uint64_t seed) noexcept
	{
		seed += 0x9e3779b97f4a7c15ull;
		seed = (seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9ull;
		seed = (seed ^ (seed >> 27)) * 0x94d049bb133111ebull;
		seed = seed ^ (seed >> 31);
		// Map upper 24 bits uniformly to [-1.f, +1.f].
		const float unit = static_cast<float>(seed >> 40) * (1.f / 16777215.f);
		return unit * 2.f - 1.f;
	}
	inline float posture_strength(controller_input::posture actual) noexcept
	{
		switch (actual)
		{
		case controller_input::posture::crouch: return 2.f;
		case controller_input::posture::prone: return 1.f;
		default: return base_strength; // Unknown posture must not grant a reduction.
		}
	}

	// H2 runtime values, verified from registered definitions: rifle=0,
	// sniper=1, MG=2, SMG=3, shotgun=4, pistol=5, grenade launcher=6, RPG=7.
	// The shared game::weapClass_t labels come from another engine version.
	// This policy is called only after an admitted firearm/projectile shot.
	inline bool long_weapon(int cls,std::string_view name={}) noexcept
	{
		const auto* tuning=tuning_for(name,cls);
		return ((cls >= 0 && cls <= 4) || cls == 6 || cls == 7) && !(tuning && tuning->short_weapon);
	}
	inline float multiplier(penalty_mode mode, bool supported, int cls,std::string_view name={},
		controller_input::posture actual=controller_input::posture::stand) noexcept
	{return actual!=controller_input::posture::prone && !supported && (mode == penalty_mode::all ||
		(mode == penalty_mode::long_weapons && long_weapon(cls,name))) ? one_hand_multiplier : 1.f;}
	inline float natural_multiplier(penalty_mode mode, bool supported, int cls,std::string_view name={},
		controller_input::posture actual=controller_input::posture::stand) noexcept
	{return actual!=controller_input::posture::prone && !supported && (mode == penalty_mode::all ||
		(mode == penalty_mode::long_weapons && long_weapon(cls,name))) ? natural_one_hand_multiplier : 1.f;}
	inline float native_pitch(float endpoint_a, float endpoint_b,
		controller_input::posture actual=controller_input::posture::stand) noexcept
	{
		if (!std::isfinite(endpoint_a) || !std::isfinite(endpoint_b) ||
			std::abs(endpoint_a) > 10000 || std::abs(endpoint_b) > 10000) return 0;
		// Authored ranges may descend (M4: -10/-15) or cross zero (AK: 5/-15).
		// Use the expected absolute speed of that uniform range so signed native
		// gun motion becomes upward VR climb without cancelling mixed signs.
		const float low = std::min(endpoint_a, endpoint_b), high = std::max(endpoint_a, endpoint_b);
		const float speed = low < 0 && high > 0 ? (low*low + high*high)/(2*(high-low)) :
			(std::abs(low) + std::abs(high))*.5f;
		return std::min(speed * native_impulse_seconds, 8.f) * posture_strength(actual);
	}
	struct entry
	{
		weapon_identity id{};
		std::uint64_t rear_revision{}, reference{};
		clock::time_point at{};
		std::uint64_t shot_count{};
		bool natural{};
		float degrees{};
		sample prev{}, impulse{};
	};
	class state
	{
	public:
		void shot(const hold& owner, std::uint64_t reference, clock::time_point at, float degrees) noexcept
		{
			shot(owner, reference, at, degrees, false, false);
		}
		void shot(const hold& owner, std::uint64_t reference, clock::time_point at, float degrees,
			bool natural, bool supported) noexcept
		{
			if (!owner.can_fire() || !reference || !std::isfinite(degrees) || degrees <= 0) return;
			const std::lock_guard lock(mutex_);
			auto* target = &entries_[0];
			for (auto& value : entries_)
			{
				if (value.id == owner.id() && value.rear_revision == owner.rear_revision && value.reference == reference)
				{target = &value; break;}
				if (value.at < target->at) target = &value;
			}
			const bool matched = target->id == owner.id() && target->rear_revision == owner.rear_revision &&
				target->reference == reference;
			if (!natural)
			{
				const float previous = matched ? evaluated(*target, at).pitch_degrees : 0.f;
				entry next{};
				next.id = owner.id();
				next.rear_revision = owner.rear_revision;
				next.reference = reference;
				next.at = at;
				next.natural = false;
				next.degrees = std::min(max_climb_degrees, std::max(0.f, previous) + degrees);
				*target = next;
				return;
			}
			const sample cur = matched ? evaluated(*target, at) : sample{};
			const std::uint64_t shot_count = matched ? (target->shot_count + 1ull) : 1ull;
			const float pitch_add = std::max(degrees * (supported ? 1.06f : 1.28f), supported ? 2.0f : 2.7f);
			const float kick_add = std::clamp(0.017f + degrees * 0.0055f, 0.018f, 0.044f) * (supported ? 1.0f : 0.90f);
			const float r_yaw = signed_hash(shot_count * 0x9e3779b97f4a7c15ull ^ reference);
			const float r_roll = signed_hash(shot_count * 0xbf58476d1ce4e5b9ull ^ (reference << 1));
			const float yaw_add = r_yaw * pitch_add * (supported ? 0.18f : 0.28f);
			const float roll_add = r_roll * pitch_add * (supported ? 0.22f : 0.34f);
			const float peak_pitch = std::clamp(cur.pitch_degrees + pitch_add, 0.f, natural_max_climb_degrees);
			const float peak_yaw = std::clamp(cur.yaw_degrees + yaw_add, -natural_max_yaw_degrees, natural_max_yaw_degrees);
			const float peak_roll = std::clamp(cur.roll_degrees + roll_add, -natural_max_roll_degrees, natural_max_roll_degrees);
			const float peak_kick = std::clamp(cur.kick_back_meters + kick_add, 0.f, natural_max_kick_back_meters);
			entry next{};
			next.id = owner.id();
			next.rear_revision = owner.rear_revision;
			next.reference = reference;
			next.at = at;
			next.shot_count = shot_count;
			next.natural = true;
			next.degrees = peak_pitch;
			next.prev = cur;
			next.impulse = {
				peak_pitch - cur.pitch_degrees,
				peak_yaw - cur.yaw_degrees,
				peak_roll - cur.roll_degrees,
				peak_kick - cur.kick_back_meters
			};
			*target = next;
		}
		sample current_sample(const hold& owner, std::uint64_t reference, clock::time_point at) const noexcept
		{
			if (!owner.can_fire() || !reference) return {};
			const std::lock_guard lock(mutex_);
			for (const auto& value : entries_)
				if (value.id == owner.id() && value.rear_revision == owner.rear_revision && value.reference == reference)
					return evaluated(value, at);
			return {};
		}
		float current(const hold& owner, std::uint64_t reference, clock::time_point at) const noexcept
		{
			return current_sample(owner, reference, at).pitch_degrees;
		}
		void clear() noexcept { const std::lock_guard lock(mutex_); entries_ = {}; }
	private:
		static sample evaluated(const entry& value, clock::time_point at) noexcept
		{
			if (at < value.at) return {};
			const float elapsed = std::chrono::duration<float>(at - value.at).count();
			if (elapsed >= 2.f) return {};
			if (!value.natural)
				return {value.degrees * std::exp(-elapsed / recovery_seconds), 0.f, 0.f, 0.f};
			const float attack = 1.f - std::exp(-elapsed / natural_attack_seconds);
			const float rot_decay = std::exp(-elapsed / natural_pitch_recovery_seconds);
			const float settle = 1.f - 0.08f * std::sin(std::min(elapsed, 0.35f) * 9.f);
			const float rot_impulse_env = std::min(1.12f, attack * rot_decay * 1.22f) * settle;
			const float rot_prev_env = rot_decay * settle;
			const float kick_decay = std::exp(-elapsed / natural_kick_recovery_seconds);
			const float kick_impulse_env = std::min(1.12f, attack * kick_decay * 1.28f);
			return {
				std::clamp(value.prev.pitch_degrees * rot_prev_env + value.impulse.pitch_degrees * rot_impulse_env,
					-2.f, natural_max_climb_degrees),
				std::clamp(value.prev.yaw_degrees * rot_prev_env + value.impulse.yaw_degrees * rot_impulse_env,
					-natural_max_yaw_degrees, natural_max_yaw_degrees),
				std::clamp(value.prev.roll_degrees * rot_prev_env + value.impulse.roll_degrees * rot_impulse_env,
					-natural_max_roll_degrees, natural_max_roll_degrees),
				std::clamp(value.prev.kick_back_meters * kick_decay + value.impulse.kick_back_meters * kick_impulse_env,
					0.f, natural_max_kick_back_meters)
			};
		}
		mutable std::mutex mutex_;
		std::array<entry, 16> entries_{}; // At most 15 physical inventory instances.
	};

	inline hands::quat axis_turn(const hands::vec& axis, float degrees) noexcept
	{
		const float radians = degrees * (3.14159265358979323846f / 180.f);
		const float sine = std::sin(radians * .5f);
		return {axis[0] * sine, axis[1] * sine, axis[2] * sine, std::cos(radians * .5f)};
	}
	inline void apply_to_pose(const hands::rig& rig, std::span<hands::bone> solved,
		int rear, int support, const std::array<hands::vec,3>& body_axis,
		const sample& recoil_sample, float units_per_meter = 39.370079f) noexcept
	{
		if (rig.count <= 0 || rig.count > 256 || rear < 0 || rear > 1 ||
			support < -1 || support > 1 || support == rear || rig.gun < 0 || rig.gun >= rig.count ||
			rig.arms[rear].wrist < 0 || rig.arms[rear].wrist >= rig.count ||
			solved.size() < std::size_t(rig.count) ||
			!std::isfinite(recoil_sample.pitch_degrees) || !std::isfinite(recoil_sample.yaw_degrees) ||
			!std::isfinite(recoil_sample.roll_degrees) || !std::isfinite(recoil_sample.kick_back_meters) ||
			!recoil_sample.active()) return;
		const float pitch = std::clamp(recoil_sample.pitch_degrees, -2.f, max_climb_degrees);
		const float yaw = std::clamp(recoil_sample.yaw_degrees, -natural_max_yaw_degrees, natural_max_yaw_degrees);
		const float roll = std::clamp(recoil_sample.roll_degrees, -natural_max_roll_degrees, natural_max_roll_degrees);
		const auto gun_rot = hands::normalize(solved[rig.gun].rotation);
		const auto forward = hands::rotate(gun_rot, {1, 0, 0});
		const auto pitch_axis = hands::rotate(gun_rot, {0, -1, 0});
		const auto up_axis = hands::rotate(gun_rot, {0, 0, 1});
		const auto q_pitch = axis_turn(pitch_axis, pitch);
		const auto q_yaw = axis_turn(up_axis, yaw);
		const auto q_roll = axis_turn(forward, roll);
		const auto turn = hands::normalize(hands::multiply(q_yaw, hands::multiply(q_pitch, q_roll)));
		const auto pivot = solved[rig.arms[rear].wrist].position;
		const float scale_units = std::isfinite(units_per_meter) && units_per_meter > 1.f ? units_per_meter : 39.370079f;
		const float kick_units = std::clamp(recoil_sample.kick_back_meters, 0.f, natural_max_kick_back_meters) * scale_units;
		auto target_pivot = hands::add(pivot, hands::scale(forward, -kick_units));
		std::array<hands::bone,256> arms{};
		bool arms_solved = false;
		if (support >= 0 || kick_units > 1e-4f)
		{
			bool rig_valid = true;
			std::array<hands::anchor,2> targets;
			std::array<hands::vec,2> shoulders;
			for (int h=0;h<2;++h)
			{
				const auto a=rig.arms[h];
				if (a.wrist<0 || a.wrist>=rig.count || a.shoulder<0 || a.shoulder>=rig.count)
				{
					rig_valid = false;
					break;
				}
				targets[h]={solved[a.wrist].position,solved[a.wrist].rotation};
				shoulders[h]=solved[a.shoulder].position;
			}
			if (!rig_valid)
			{
				if (support >= 0) return;
				target_pivot = pivot;
			}
			else
			{
				const auto try_solve = [&](const hands::vec& chosen_pivot) noexcept -> bool
				{
					targets[rear] = {chosen_pivot, solved[rig.arms[rear].wrist].rotation};
					hands::bone desired_support{};
					if (support >= 0)
					{
						const auto support_wrist = rig.arms[support].wrist;
						desired_support = hands::transformed(solved[support_wrist], pivot, chosen_pivot, turn);
						targets[support] = {desired_support.position, desired_support.rotation};
					}
					std::array<bool,2> limited{};
					if (!hands::solve_arms(rig, solved, targets, shoulders, body_axis, arms, limited)) return false;
					if (support >= 0)
					{
						const auto support_wrist = rig.arms[support].wrist;
						// Keep the support contact exact even at maximum arm reach, matching
						// the existing physical-part constraint's forearm stretch policy.
						const auto correction = hands::sub(desired_support.position, arms[support_wrist].position);
						for (int i=0;i<rig.count;++i)
							if (!rig.weapon_bones[i] && hands::descendant(i,support_wrist,rig))
								arms[i].position=hands::add(arms[i].position,correction);
					}
					return true;
				};
				arms_solved = try_solve(target_pivot);
				if (!arms_solved && kick_units > 1e-4f)
				{
					target_pivot = pivot;
					if (support >= 0)
						arms_solved = try_solve(pivot);
				}
			}
		}
		// Apply rigid recoil kickback and rotation to the firing wrist, authored
		// fingers and receiver. Solved shoulder/elbow chains absorb the impulse.
		// If IK rejects a two-handed hold at max reach, keep the support hand
		// rigidly transformed with the weapon so recoil is never silently dropped.
		for (int i = 0; i < rig.count; ++i)
			if (rig.weapon_bones[i] || hands::descendant(i,rig.arms[rear].wrist,rig))
				solved[i] = hands::transformed(solved[i], pivot, target_pivot, turn);
			else if (arms_solved && hands::descendant(i,rig.arms[rear].shoulder,rig)) solved[i]=arms[i];
			else if (support>=0 && arms_solved && hands::descendant(i,rig.arms[support].shoulder,rig)) solved[i]=arms[i];
			else if (support>=0 && !arms_solved && hands::descendant(i,rig.arms[support].wrist,rig))
				solved[i] = hands::transformed(solved[i], pivot, target_pivot, turn);
	}
	inline void apply_to_pose(const hands::rig& rig, std::span<hands::bone> solved,
		int rear, int support, const std::array<hands::vec,3>& body_axis, float degrees) noexcept
	{
		if (degrees <= 0.f) return;
		apply_to_pose(rig, solved, rear, support, body_axis, sample{degrees, 0.f, 0.f, 0.f});
	}
	void confirmed_shot(const hold& owner, std::uint64_t reference, clock::time_point at,
		controller_input::posture actual) noexcept;
	sample current_sample(const hold& owner, std::uint64_t reference, clock::time_point at) noexcept;
	float current_climb(const hold& owner, std::uint64_t reference, clock::time_point at) noexcept;
	void clear() noexcept;
}
